#define _GNU_SOURCE
#include "mgen-hints.h"
#include "mvhh.h"
#include "mgen-hints-wire.h"
#include "mgen-hints-catalog.h"
#include "mgen-final-client.h"
#include "mvgp-worker-config.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <openssl/rand.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <pthread.h>
#include <stdatomic.h>
#include <inttypes.h>
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

enum { HH_LIMIT=786432, HH_FAMILIES=96, HH_LOCAL=12, HH_JOBS=128, HH_TTL=86400, HH_RENEW_SECONDS=600, HH_LEASE_SECONDS=3600 };
enum { DEVELOPMENT_QUEUE=8192, DEVELOPMENT_BATCH=HH_LIVE_DEVELOPMENT_ROWS, DEVELOPMENT_FILES=512,
       DEVELOPMENT_PAUSE=4096, DEVELOPMENT_RESUME=2048 };
static int worker_index(const char *name)
{
    if (name)
        for (unsigned slot = 0; slot < HH_WORKERS; slot++)
            if (!strcmp(name, hh_worker_name(slot))) return (int)slot;
    return -1;
}

static const char *const modes[]={"exact","variation","component","reuse"};
static const unsigned attempts_per_mode[]={1,4,2,1};
static const char *const terminal[]={"evaluated","cached","trained","retained","duplicate","incompatible","no_budget","no_variation","unknown","placebo"};
static const char *const development_sources[]={"exact_new","exact_reuse","label_import"};
static const char *const development_decisions[]={"passed","blocked","unobserved"};

typedef struct HhLegacy {
    struct sockaddr_un address;
    char generation[37], cohort[65];
    unsigned source;
    json_object *guide;
    atomic_bool failed;
} HhLegacy;

typedef struct {
    GpHintEvidence evidence;
    char strategy[65];
    uint64_t seq;
    unsigned source,decision;
} DevelopmentRecord;

typedef struct {
    GpContract contract;
    pthread_t writer;
    pthread_cond_t wake;
    bool stopping,prior_incomplete,retrying;
    int dir;
    char path[PATH_MAX],cursor_path[PATH_MAX],active_path[PATH_MAX],loss_path[PATH_MAX],unsealed_path[PATH_MAX],process[65];
    uint64_t next_cursor;
    unsigned head,count,writing;
    uint64_t accepted,skipped_pressure,dropped_full,dropped_shutdown,rejected_local,write_failures,write_retries,pauses;
    atomic_uint files,pending_files;
    atomic_uint_fast64_t pending_rows,posted_rows,rejected_remote,spool_errors,sealed_until;
    DevelopmentRecord queue[DEVELOPMENT_QUEUE];
} HhDevelopment;

static pthread_mutex_t development_lock=PTHREAD_MUTEX_INITIALIZER;
static HhDevelopment *development_active;
static struct HhExchange *development_owner;
static atomic_bool development_enabled;
static atomic_bool development_paused;
static uint64_t development_sequence;

typedef struct {
    char family[112], last_id[65];
    char *body;
    int64_t margin;
    unsigned measured;
    char annual_profile[HH_MAX_YEARS*6+6];
    double risk_deficit, trade_deficit;
    time_t updated;
    bool sending;
} OfferSlot;
typedef struct {
    json_object *envelope;
    unsigned uses[4];
    unsigned capabilities, family;
    bool capabilities_known,trace_available;
    time_t expires,capabilities_checked;
} Donor;
typedef struct {
    uint32_t annual_profit,annual_trades;
    bool complete_development,drawdown;
} Clarification;
typedef struct {
    HhAttempt attempt;
    char *reservation, *outcome;
    struct timespec started;
    json_object *donor_observation,*selected;
    Clarification clarification;
    bool claimed,durable,ephemeral;
    long lease_error;
    char outbox[PATH_MAX];
    time_t confirmed;
} Job;
typedef struct HhExchange {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    pthread_t receiver,publisher;
    bool receiver_started,publisher_started;
    atomic_bool stopping,reconnect;
    bool connected,ir_negotiated,catalog_negotiated,recovery_pending,lstm_telemetry_negotiated,lineage_negotiated;
    bool lineage_draining;
    unsigned research_turn;
    unsigned credits, enabled, edge_mask, source, family_cursor, job_cursor, donor_cursor[HH_WORKERS];
    char directory[PATH_MAX],outbox[PATH_MAX];
    char session[37],generation[37],context[65],routing_scope[65],catalog[65],catalog_definition[HH_CATALOG_SIZE];
    char *credentials[HH_AUTH_FIELDS];
    unsigned char auth_key[HH_WIRE_TAG];
    const volatile sig_atomic_t *worker_stopping;
    OfferSlot slots[HH_FAMILIES];
    json_object *source_feedback,*receiver_feedback,*canary;
    char canary_sha[65];
    char expected_relay[65], relay_binary[65];
    bool registered_study, refinement;
    HhDevelopment *development;
    GpContract development_contract;
    bool development_requested;
    time_t development_retry_at;
    time_t development_scan;
    Job jobs[HH_JOBS];
    Donor donors[HH_WORKERS][HH_LOCAL];
    unsigned incoming_cursor[HH_WORKERS];
    int64_t acks[HH_WORKERS], received_seq[HH_WORKERS];
    char ack_offers[HH_WORKERS][65];
    char line[HH_LIMIT+512];
    size_t used;
    char mode[16],cohort[65],selector[16],family_work[48];
    uint64_t random,exposure_remainder,scheduled;
    char trace_dir[PATH_MAX],lineage_path[PATH_MAX],lineage_cursor_path[PATH_MAX],lineage_pending[PATH_MAX],training_image[PATH_MAX];
    uint64_t lineage_base,lineage_cursor,lineage_bytes,lineage_rows,lineage_windows;
    time_t lineage_scan;
    bool lineage_error;
    json_object *trace_rows;
    json_object *replay, *replay_ids, *replay_reverse;
    json_object *replay_pending_offers[HH_WORKERS][HH_LOCAL];
    size_t replay_cursor;
    bool replay_diverged;
    char replay_sha[65];
    uint64_t trace_sequence, trace_lost;
    time_t trace_since, trace_scan;
    char counter_epoch[37];
    uint64_t pairs[5],evaluations_saved,guided_local_records;
    bool local_baseline_known,local_baseline_eligible;
    int64_t local_baseline_margin;
    uint64_t sent,received,coalesced,oversize,unconfirmed,duplicates,quarantined;
    uint64_t polls,offline_polls,no_donors,waiting_lease,no_slot,lease_capacity_blocks,lease_request_errors,lease_requested;
    uint64_t capability_count[6];
    uint64_t unsupported_subtrees,cooldown_count;
    uint64_t clarification_started,clarification_finished,clarification_observed,clarification_cost_ns;
    json_object *last_clarification;
    uint64_t complementary_offers,queued_profiles_replaced;
} HhExchange;

static json_object *member(const json_object *o,const char *key)
{
    json_object *v=NULL;
    return o && json_object_object_get_ex(o,key,&v)?v:NULL;
}
static const char *field(const json_object *o,const char *key)
{
    json_object *v=member(o,key);
    return json_object_is_type(v,json_type_string)?json_object_get_string(v):"";
}
static int index_of(const char *s,const char *const *list,size_t count)
{
    for(size_t i=0;s && i<count;i++) if(!strcmp(s,list[i])) return (int)i;
    return -1;
}
static bool digest(const char *s)
{
    return s && strlen(s)==64 && strspn(s,"0123456789abcdef")==64;
}
static bool valid_development_outcome(const HhExchange *exchange,json_object *offer,int source)
{
    json_object *outcome=member(offer,"development_outcome");
    char key[65];
    if(strcmp(field(outcome,"schema"),"mgen-outcome/1") || strcmp(field(outcome,"data_role"),"development") ||
       strcmp(field(outcome,"projection"),"hh-development/2") ||
       !mgen_context_evaluation_key(exchange->context,field(offer,"strategy_id"),key) ||
       strcmp(field(outcome,"evaluation_key"),key)) return false;
    bool annual_drawdown=hh_lstm_worker(exchange->source) && hh_lstm_worker((unsigned)source);
    if(strcmp(field(offer,"reuse_observations"),annual_drawdown?
              "annual-net-trades-dd:global-dd":"annual-net-trades:global-dd")) return false;
    json_object *expected=hh_development_learning_mask(member(offer,"development"),annual_drawdown);
    bool valid=expected && json_object_array_length(expected)>0 &&
        json_object_equal(expected,member(outcome,"reusable_learning_mask"));
    json_object_put(expected);
    return valid;
}
static bool uuid(const char *s)
{
    if(!s || strlen(s)!=36) return false;
    for(size_t i=0;i<36;i++) {
        if(i==8 || i==13 || i==18 || i==23) {if(s[i]!='-') return false;}
        else if(!strchr("0123456789abcdef",s[i])) return false;
    }
    return true;
}
static void hash_string(const char *s,char out[65])
{
    unsigned char bytes[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char *)s,strlen(s),bytes);
    for(unsigned i=0;i<sizeof bytes;i++) snprintf(out+i*2,3,"%02x",bytes[i]);
}
static const char label_manifest[]=
    "hh-development/2|from-inclusive:until-exclusive|calendar:utc-close|net:usd-cent:after-costs|"
    "trades:closed-count|drawdown:peak-to-equity-percent|years:observed-only|annual-drawdown:optional-mask|"
    "complete:all-requested-years|deficits:ppm:observed-only|eligibility:scoped-policy|fills:hh-fill-ledger/1";
static bool ledger_ready(GpHintLedger *ledger)
{
    if(!ledger->failed && !ledger->digest) {
        static const char domain[]="hh-fill-ledger/1";
        ledger->digest=EVP_MD_CTX_new();
        if(!ledger->digest || EVP_DigestInit_ex(ledger->digest,EVP_sha256(),NULL)!=1 ||
           EVP_DigestUpdate(ledger->digest,domain,sizeof domain-1)!=1) ledger->failed=true;
    }
    return !ledger->failed;
}
static uint64_t scoring_clock(void)
{
    struct timespec t;
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t)==0 ? (uint64_t)t.tv_sec*1000000000+t.tv_nsec : 0;
}
void hh_ledger_start(GpHintLedger *ledger)
{
    ledger->cpu_started_ns=scoring_clock();
}
void hh_ledger_trade(GpHintLedger *ledger,const LabTrade *trade)
{
    if(!ledger_ready(ledger)) return;
    const double raw[]={trade->entry_price,trade->exit_price,trade->volume};
    const double money[]={trade->gross,trade->entry_fee,trade->exit_fee,trade->net};
    uint64_t words[11]={(uint64_t)trade->entry_at,(uint64_t)trade->exit_at,(uint64_t)(int64_t)trade->side,(uint64_t)(int64_t)trade->reason};
    _Static_assert(sizeof(double)==sizeof(uint64_t),"64-bit fill encoding");
    for(unsigned i=0;i<3;i++) memcpy(&words[4+i],&raw[i],sizeof words[0]);
    for(unsigned i=0;i<4;i++) {
        int64_t units;
        if(!lab_money_units(money[i],&units)) {ledger->failed=true;return;}
        words[7+i]=(uint64_t)units;
        if(!ledger->cost_overflow && i<3) {
            int64_t *sum=i==0?&ledger->gross_units:&ledger->fee_units;
            if(__builtin_add_overflow(*sum,units,sum)) ledger->cost_overflow=true;
        }
    }
    unsigned char bytes[sizeof words];
    for(unsigned i=0;i<11;i++) for(unsigned j=0;j<8;j++) bytes[8*i+j]=(unsigned char)(words[i]>>(8*j));
    if(EVP_DigestUpdate(ledger->digest,bytes,sizeof bytes)!=1) ledger->failed=true;
}
void hh_ledger_finish(GpHintLedger *ledger,char sha[65])
{
    unsigned char bytes[32];unsigned int length=0;
    uint64_t end=scoring_clock();
    if(ledger->cpu_started_ns && end>=ledger->cpu_started_ns) ledger->cpu_ns=end-ledger->cpu_started_ns;
    sha[0]=0;
    if(ledger_ready(ledger) && EVP_DigestFinal_ex(ledger->digest,bytes,&length)==1 && length==sizeof bytes)
        for(unsigned i=0;i<sizeof bytes;i++) snprintf(sha+2*i,3,"%02x",bytes[i]);
    EVP_MD_CTX_free(ledger->digest);ledger->digest=NULL;
}
static pthread_once_t label_once=PTHREAD_ONCE_INIT;
static char label_id[65];
static void derive_label_profile(void)
{
    char recipe[sizeof label_manifest+1];
    snprintf(recipe,sizeof recipe,"%s|",label_manifest);
    hash_string(recipe,label_id);
}
const char *hh_label_profile(void)
{
    pthread_once(&label_once,derive_label_profile);
    return label_id[0]?label_id:NULL;
}
static bool make_attempt(char out[37])
{
    unsigned char bytes[16];
    if(RAND_bytes(bytes,sizeof bytes)!=1) return false;
    bytes[6]=(bytes[6]&15)|64; bytes[8]=(bytes[8]&63)|128;
    size_t at=0;
    for(size_t i=0;i<sizeof bytes;i++) {
        if(i==4 || i==6 || i==8 || i==10) out[at++]='-';
        snprintf(out+at,3,"%02x",bytes[i]); at+=2;
    }
    return true;
}
static char *wire_result(json_object *obj,bool *oversize)
{
    const char *s=obj?json_object_to_json_string_ext(obj,JSON_C_TO_STRING_PLAIN):NULL;
    *oversize=s && strlen(s)>HH_LIMIT;
    return s && !*oversize?strdup(s):NULL;
}
static char *wire(json_object *obj)
{
    bool oversize;
    return wire_result(obj,&oversize);
}
static void add_string(json_object *o,const char *name,const char *s)
{
    json_object_object_add(o,name,json_object_new_string(s));
}

static json_object *legacy_request(HhLegacy *legacy,const char *operation,json_object *descriptor,int64_t margin)
{
    json_object *request=json_object_new_object();
    if(!request) {atomic_store(&legacy->failed,true);return NULL;}
    add_string(request,"op",operation);
    add_string(request,"generation",legacy->generation);
    add_string(request,"cohort",legacy->cohort);
    if(descriptor) {
        json_object *family=json_object_new_object();
        if(!family) {json_object_put(request);atomic_store(&legacy->failed,true);return NULL;}
        json_object_object_add(family,"direction",json_object_get(member(descriptor,"direction")));
        json_object_object_add(family,"entry",json_object_get(member(descriptor,"entry")));
        json_object_object_add(family,"exit",json_object_get(member(descriptor,"exit")));
        json_object_object_add(request,"descriptor",family);
        json_object_object_add(request,"margin_cents",json_object_new_int64(margin));
    }
    const char *body=json_object_to_json_string_ext(request,JSON_C_TO_STRING_PLAIN);
    const size_t length=body?strlen(body):0;
    int fd=length && length<=HH_LIMIT?socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0):-1;
    json_object *reply=NULL;
    const struct timeval timeout={.tv_usec=200000};
    if(fd<0 || setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof timeout) ||
       setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof timeout) ||
       connect(fd,(const struct sockaddr *)&legacy->address,sizeof legacy->address)) goto done;
    size_t off=0;
    while(off<length) {
        ssize_t written=send(fd,body+off,length-off,MSG_NOSIGNAL);
        if(written<0 && errno==EINTR) continue;
        if(written<=0) goto done;
        off+=(size_t)written;
    }
    if(send(fd,"\n",1,MSG_NOSIGNAL)!=1) goto done;
    char frame[16384];
    off=0;
    while(off<sizeof frame) {
        ssize_t count=recv(fd,frame+off,sizeof frame-off,0);
        if(count<0 && errno==EINTR) continue;
        if(count<=0) break;
        const char *end=memchr(frame+off,'\n',(size_t)count);
        if(end) {
            struct json_tokener *tok=json_tokener_new();
            if(!tok) break;
            const size_t size=(size_t)(end-frame)+1;
            json_tokener_set_flags(tok,JSON_TOKENER_STRICT);
            reply=json_tokener_parse_ex(tok,frame,(int)size);
            if(json_tokener_get_error(tok)!=json_tokener_success || json_tokener_get_parse_end(tok)!=size ||
               !json_object_is_type(reply,json_type_object) ||
               !json_object_is_type(member(reply,"ok"),json_type_boolean) ||
               !json_object_get_boolean(member(reply,"ok")) || strcmp(field(reply,"generation"),legacy->generation) ||
               strcmp(field(reply,"cohort"),legacy->cohort)) {
                json_object_put(reply); reply=NULL;
            }
            json_tokener_free(tok);
            break;
        }
        off+=(size_t)count;
    }
done:
    if(fd>=0) close(fd);
    json_object_put(request);
    if(!reply) atomic_store(&legacy->failed,true);
    return reply;
}

bool hh_legacy(const MgenHints *hints)
{
    return hints && hints->legacy;
}

bool hh_live_search(const MgenHints *hints)
{
    return hints && hints->exchange && !hints->exchange->registered_study && !hints->exchange->replay;
}

bool hh_legacy_requested(void)
{
    return false;
}

bool hh_legacy_healthy(const MgenHints *hints)
{
    return !hh_legacy(hints) || !atomic_load(&hints->legacy->failed);
}

static unsigned development_name_rows(const char *name)
{
    if(strlen(name)<29 || name[20]!='.' || strspn(name,"0123456789")!=20 ||
       strspn(name+21,"0123456789")!=3 || strncmp(name+24,".json",5)) return 0;
    unsigned rows=(unsigned)(name[21]-'0')*100u+(unsigned)(name[22]-'0')*10u+(unsigned)(name[23]-'0');
    return rows<=DEVELOPMENT_BATCH?rows:0;
}

static bool development_path(const HhDevelopment *d,const char *name,char path[PATH_MAX])
{
    int n=snprintf(path,PATH_MAX,"%s/%s",d->path,name);
    return n>0 && n<PATH_MAX;
}

static void development_mark_loss(HhDevelopment *d)
{
    if(access(d->loss_path,F_OK) && !gp_write_atomic(d->loss_path,"1\n",2)) atomic_fetch_add(&d->spool_errors,1);
}

static void development_admission(HhDevelopment *d)
{
    if(d!=development_active) return;
    bool paused=atomic_load_explicit(&development_paused,memory_order_relaxed);
    unsigned pending=d->count+d->writing;
    bool pause=d->retrying || pending>=(paused?DEVELOPMENT_RESUME:DEVELOPMENT_PAUSE);
    if(pause!=paused) {
        d->pauses+=pause;
        atomic_store_explicit(&development_paused,pause,memory_order_release);
    }
}

static bool development_spool(HhExchange *x,const DevelopmentRecord *records,unsigned count,
                              unsigned *used,unsigned *saved,unsigned *invalid)
{
    HhDevelopment *d=x->development;
    if(*d->unsealed_path) {
        if((unlink(d->unsealed_path) && errno!=ENOENT) || fsync(d->dir)) return false;
        d->unsealed_path[0]='\0';
    }
    json_object *packet=json_object_new_object(),*rows=json_object_new_array();
    if(!packet || !rows) {json_object_put(packet);json_object_put(rows);return false;}
    add_string(packet,"schema","hh-development-operations/1");
    add_string(packet,"run",x->generation);add_string(packet,"cohort",x->cohort);
    json_object_object_add(packet,"rows",rows);
    size_t estimated=0;
    for(unsigned i=0;i<count;i++) {
        const DevelopmentRecord *record=records+i;
        json_object *observation=gp_development_document(&d->contract,record->strategy,&record->evidence,
            development_sources[record->source],development_decisions[record->decision]);
        json_object *row=observation?json_object_new_object():NULL;
        if(!row) {json_object_put(observation);(*invalid)++;(*used)++;continue;}
        char id[88];
        snprintf(id,sizeof(id),"%s:%" PRIu64,d->process,record->seq);
        add_string(row,"event","development_outcome"); add_string(row,"event_id",id); add_string(row,"strategy_id",record->strategy);
        json_object_object_add(row,"observation",observation);
        const char *text=json_object_to_json_string_ext(row,JSON_C_TO_STRING_PLAIN);
        size_t bytes=text?strlen(text):0;
        if(bytes && bytes<HH_LIMIT-1024 && estimated+bytes+1>HH_LIMIT-1024) {json_object_put(row);break;}
        (*used)++;
        if(!bytes || bytes>=HH_LIMIT-1024 || json_object_array_add(rows,row)) {json_object_put(row);(*invalid)++;}
        else estimated+=bytes+1;
    }
    *saved=(unsigned)json_object_array_length(rows);
    if(!*saved) {json_object_put(packet);return true;}
    uint64_t start=d->next_cursor,end=start+*saved;
    if(end>INT64_MAX || end<=start) {json_object_put(packet);return false;}
    json_object_object_add(packet,"start",json_object_new_uint64(start));
    json_object_object_add(packet,"end",json_object_new_uint64(end));
    char name[40],path[PATH_MAX],cursor[32];
    snprintf(name,sizeof(name),"%020" PRIu64 ".%03u.json",start,*saved);
    if(development_name_rows(name)!=*saved) {json_object_put(packet);return false;}
    int length=snprintf(cursor,sizeof(cursor),"%" PRIu64 "\n",end);
    char *body=wire(packet);
    json_object_put(packet);
    bool ok=body && development_path(d,name,path) && gp_write_atomic(d->cursor_path,cursor,(size_t)length);
    if(ok) {
        d->next_cursor=end;
        ok=gp_write_atomic(path,body,strlen(body));
        if(!ok && ((unlink(path) && errno!=ENOENT) || fsync(d->dir))) strcpy(d->unsealed_path,path);
    }
    free(body);
    return ok;
}

static void *development_writer(void *arg)
{
    HhExchange *x=arg;
    HhDevelopment *d=x->development;
    DevelopmentRecord batch[DEVELOPMENT_BATCH];
    unsigned carry=0;
    pthread_mutex_lock(&development_lock);
    for(;;) {
        bool full=!d->stopping && atomic_load(&d->files)>=DEVELOPMENT_FILES;
        if(d->stopping && !d->count && !carry) break;
        if((!d->count && !carry) || full) {pthread_cond_wait(&d->wake,&development_lock);continue;}
        if(!d->stopping && carry+d->count<DEVELOPMENT_BATCH) {
            struct timespec until;
            if(!clock_gettime(CLOCK_REALTIME,&until)) {
                until.tv_sec++;
                while(!d->stopping && carry+d->count<DEVELOPMENT_BATCH &&
                      pthread_cond_timedwait(&d->wake,&development_lock,&until)==0) {}
            }
        }
        unsigned available=DEVELOPMENT_BATCH-carry;
        unsigned pulled=d->count<available?d->count:available;
        for(unsigned i=0;i<pulled;i++) batch[carry+i]=d->queue[(d->head+i)%DEVELOPMENT_QUEUE];
        d->head=(d->head+pulled)%DEVELOPMENT_QUEUE;
        d->count-=pulled;
        unsigned n=carry+pulled;
        d->writing=n;
        pthread_mutex_unlock(&development_lock);
        unsigned used=0,saved=0,invalid=0;
        bool written=development_spool(x,batch,n,&used,&saved,&invalid);
        if(!written) {
            pthread_mutex_lock(&development_lock);
            if(d->stopping) {
                d->write_failures+=n;
                d->dropped_shutdown+=d->count;
                d->count=d->writing=0;
                break;
            }
            carry=n;
            d->retrying=true;
            d->write_retries++;
            development_admission(d);
            struct timespec until;
            if(!clock_gettime(CLOCK_REALTIME,&until)) {
                until.tv_sec++;
                while(!d->stopping && pthread_cond_timedwait(&d->wake,&development_lock,&until)==0) {}
            }
            continue;
        }
        if(invalid) development_mark_loss(d);
        if(!used) used=n;
        carry=n-used;
        if(carry) memmove(batch,batch+used,carry*sizeof(*batch));
        pthread_mutex_lock(&development_lock);
        d->writing=carry;
        d->retrying=false;
        d->rejected_local+=invalid;
        development_admission(d);
        if(saved) {
            atomic_fetch_add(&d->files,1);
            atomic_fetch_add(&d->pending_rows,saved);
            atomic_store(&d->sealed_until,d->next_cursor);
            atomic_fetch_add(&d->pending_files,1);
            pthread_cond_signal(&x->wake);
        }
    }
    bool lost=d->skipped_pressure || d->dropped_full || d->dropped_shutdown || d->rejected_local || d->write_failures;
    pthread_mutex_unlock(&development_lock);
    if(lost) development_mark_loss(d);
    return NULL;
}

bool hh_development_recording(void)
{
    return atomic_load(&development_enabled);
}

bool hh_development_ready(void)
{
    return !atomic_load_explicit(&development_paused,memory_order_acquire);
}

bool hh_development_queue(const char strategy[65],const GpHintEvidence *observed,const char *source,const char *decision)
{
#ifdef MVGP
    if(pthread_mutex_trylock(&development_lock)) return false;
#else
    pthread_mutex_lock(&development_lock);
#endif
    HhDevelopment *d=development_active;
    bool ok=false;
    if(d) {
        int origin=index_of(source,development_sources,sizeof(development_sources)/sizeof(*development_sources));
        int outcome=index_of(decision,development_decisions,sizeof(development_decisions)/sizeof(*development_decisions));
        if(!observed || !digest(strategy) || origin<0 || outcome<0 || development_sequence==INT64_MAX) d->rejected_local++;
        else if(d->count==DEVELOPMENT_QUEUE) d->dropped_full++;
        else if(atomic_load_explicit(&development_paused,memory_order_relaxed)) d->skipped_pressure++;
        else {
            DevelopmentRecord *row=&d->queue[(d->head+d->count)%DEVELOPMENT_QUEUE];
            *row=(DevelopmentRecord){.evidence=*observed,.seq=++development_sequence,.source=(unsigned)origin,.decision=(unsigned)outcome};
            memcpy(row->strategy,strategy,sizeof(row->strategy));
            if(++d->count==1 || d->count+d->writing==DEVELOPMENT_BATCH) pthread_cond_signal(&d->wake);
            development_admission(d);
            d->accepted++;ok=true;
        }
    }
    pthread_mutex_unlock(&development_lock);
    return ok;
}

static json_object *development_packet(const HhExchange *x,const char *path)
{
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    struct stat info;
    json_object *packet=fd>=0 && !fstat(fd,&info) && S_ISREG(info.st_mode) && info.st_size<=HH_LIMIT
        ? json_object_from_fd_ex(fd,128):NULL;
    if(fd>=0) close(fd);
    json_object *rows=member(packet,"rows");
    uint64_t first=json_object_get_uint64(member(packet,"start")),end=json_object_get_uint64(member(packet,"end"));
    if(strcmp(field(packet,"schema"),"hh-development-operations/1") || strcmp(field(packet,"run"),x->generation) ||
       strcmp(field(packet,"cohort"),x->cohort) || !json_object_is_type(rows,json_type_array) ||
       !first || end<=first || end>INT64_MAX || end-first!=json_object_array_length(rows) || end-first>DEVELOPMENT_BATCH) {
        json_object_put(packet);
        return NULL;
    }
    return packet;
}

static bool development_recover(HhExchange *x,HhDevelopment *d)
{
    FILE *cursor=fopen(d->cursor_path,"r");
    if(cursor) {
        uint64_t offset=0;
        bool ok=fscanf(cursor,"%" SCNu64,&offset)==1 && offset && offset<=INT64_MAX;
        fclose(cursor);
        if(!ok) return false;
        if(offset>d->next_cursor) d->next_cursor=offset;
    } else if(errno!=ENOENT) return false;
    DIR *directory=opendir(d->path);
    if(!directory) return false;
    struct dirent *entry;
    while((entry=readdir(directory))) {
        const char *name=entry->d_name;
        unsigned rows=development_name_rows(name);
        if(!rows) continue;
        if(name[29]) {
            if(!strncmp(name+29,".http-",6)) {
                atomic_fetch_add(&d->files,1);
                atomic_fetch_add(&d->rejected_remote,rows);
            }
            continue;
        }
        atomic_fetch_add(&d->files,1);
        atomic_fetch_add(&d->pending_files,1);
        atomic_fetch_add(&d->pending_rows,rows);
        char path[PATH_MAX];
        json_object *packet=development_path(d,name,path)?development_packet(x,path):NULL;
        if(packet) {
            uint64_t end=json_object_get_uint64(member(packet,"end"));
            if(end>d->next_cursor) d->next_cursor=end;
            json_object_put(packet);
        } else {
            d->prior_incomplete=true;
            atomic_fetch_add(&d->spool_errors,1);
        }
    }
    closedir(directory);
    return true;
}

static bool development_start(HhExchange *x)
{
    const char *process=gp_process_instance();
    if(!process) return false;
    HhDevelopment *d=calloc(1,sizeof(*d));
    if(!d) return false;
    d->dir=-1;d->contract=x->development_contract;d->next_cursor=gp_realtime_ns();
    hash_string(process,d->process);
    int length=snprintf(d->path,sizeof(d->path),"%s/hh-development-%s-%s",x->directory,x->generation,x->context);
    bool ok=length>0 && (size_t)length<sizeof(d->path) && (!mkdir(d->path,0700) || errno==EEXIST) &&
        development_path(d,"cursor",d->cursor_path) && development_path(d,"active",d->active_path) &&
        development_path(d,"incomplete",d->loss_path) && d->next_cursor && d->next_cursor<=INT64_MAX;
    if(ok) {
        d->dir=open(d->path,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
        ok=d->dir>=0 && !flock(d->dir,LOCK_EX|LOCK_NB) && development_recover(x,d);
    }
    bool marked=false;
    if(ok) {
        d->prior_incomplete|=access(d->active_path,F_OK)==0 || access(d->loss_path,F_OK)==0;
        if(d->prior_incomplete) development_mark_loss(d);
        atomic_store(&d->sealed_until,d->next_cursor);
        marked=ok=gp_write_atomic(d->active_path,d->process,strlen(d->process));
    }
    bool condition=ok && !pthread_cond_init(&d->wake,NULL);
    if(condition) {
        pthread_mutex_lock(&x->lock);
        pthread_mutex_lock(&development_lock);
        if(!atomic_load(&x->stopping) && development_owner==x && !development_active && !x->development) {
            x->development=d;
            if(!pthread_create(&d->writer,NULL,development_writer,x)) {
                development_active=d;
                x->development_retry_at=0;
                atomic_store(&development_enabled,true);
                atomic_store_explicit(&development_paused,false,memory_order_release);
                pthread_mutex_unlock(&development_lock);
                pthread_mutex_unlock(&x->lock);
                return true;
            }
            x->development=NULL;
        }
        pthread_mutex_unlock(&development_lock);
        pthread_mutex_unlock(&x->lock);
        pthread_cond_destroy(&d->wake);
    }
    if(marked && ((unlink(d->active_path) && errno!=ENOENT) || fsync(d->dir)))
        fprintf(stderr,"HH development spool could not clear its failed startup marker\n");
    if(d->dir>=0) close(d->dir);
    free(d);
    return false;
}

bool hh_development_bind(MgenHints *hints,const GpContract *contract)
{
    HhExchange *x=hints?hints->exchange:NULL;
    if(!x || !x->publisher_started) return true;
    if(!contract || strcmp(contract->generation,x->generation) || strcmp(contract->engine_id,hh_worker_engine(x->source)) ||
       strcmp(contract->evaluation_context_sha,x->context)) return false;
    pthread_mutex_lock(&x->lock);
    x->development_contract=*contract;
    if(x->registered_study) {pthread_mutex_unlock(&x->lock);return true;}
    pthread_mutex_lock(&development_lock);
    if(atomic_load(&x->stopping) || development_owner) {
        bool running=development_owner==x && x->development;
        pthread_mutex_unlock(&development_lock);
        pthread_mutex_unlock(&x->lock);
        return running;
    }
    development_owner=x;
    x->development_requested=true;
    atomic_store_explicit(&development_paused,true,memory_order_release);
    pthread_mutex_unlock(&development_lock);
    pthread_mutex_unlock(&x->lock);
    if(development_start(x)) return true;
    pthread_mutex_lock(&x->lock);
    x->development_retry_at=time(NULL)+5;
    pthread_cond_signal(&x->wake);
    pthread_mutex_unlock(&x->lock);
    return false;
}
static bool checkpoint_trace(HhExchange *x,bool seal)
{
    if(!x->trace_rows || !json_object_array_length(x->trace_rows)) return true;
    size_t count=json_object_array_length(x->trace_rows);
    uint64_t first=x->trace_sequence-count+1;
    char file[PATH_MAX];
    int len=snprintf(file,sizeof file,"%s/%s.%020" PRIu64 ".pending",x->trace_dir,x->counter_epoch,first);
    json_object *packet=json_object_new_object();
    if(len<=0 || (size_t)len>=sizeof file || !packet) {json_object_put(packet);return false;}
    add_string(packet,"schema","hh-opportunities/1");add_string(packet,"epoch",x->counter_epoch);
    add_string(packet,"run",x->generation);add_string(packet,"cohort",x->cohort);
    json_object_object_add(packet,"first",json_object_new_uint64(first));
    json_object_object_add(packet,"rows",json_object_get(x->trace_rows));
    const char *body=json_object_to_json_string_ext(packet,JSON_C_TO_STRING_PLAIN);
    bool ok=gp_write_atomic(file,body,strlen(body));
    json_object_put(packet);
    if(ok && seal) {
        char ready[PATH_MAX];memcpy(ready,file,(size_t)len+1);
        ready[len-8]=0;
        ok=rename(file,ready)==0;
        if(ok) {json_object_put(x->trace_rows);x->trace_rows=NULL;x->trace_since=0;}
    }
    return ok;
}
static void replay_stop(HhExchange *x,const char *reason)
{
    if(x->replay_diverged) return;
    x->replay_diverged=true;
    atomic_store(&x->stopping,true);
    pthread_cond_broadcast(&x->wake);
    fprintf(stderr,"HH replay %s diverged at event %zu (%s)\n",x->replay_sha,x->replay_cursor+1,reason);
}

static json_object *replay_next(const HhExchange *x)
{
    json_object *events=member(x->replay,"events");
    return json_object_is_type(events,json_type_array)?json_object_array_get_idx(events,x->replay_cursor):NULL;
}

static const char *replay_part(json_object *event,size_t i)
{
    if(!json_object_is_type(event,json_type_array)) return "";
    json_object *part=json_object_array_get_idx(event,i);
    return json_object_is_type(part,json_type_string)?json_object_get_string(part):"";
}

static bool replay_identity(HhExchange *x,const char *expected,const char *actual,bool bind)
{
    if(!actual) actual="";
    if(!*expected || !*actual) return !*expected && !*actual;
    const char *mapped=field(x->replay_ids,expected);
    if(*mapped) return !strcmp(mapped,actual);
    if(!bind || *field(x->replay_reverse,actual)) return false;
    add_string(x->replay_ids,expected,actual);
    add_string(x->replay_reverse,actual,expected);
    return true;
}

static bool replay_event(HhExchange *x,const char *reason,unsigned count,const char *id,const char *detail)
{
    if(!x->replay) return true;
    if(x->replay_diverged) return false;
    json_object *next=replay_next(x);
    if(!next && !strcmp(reason,"input_disconnected")) return true;
    bool lease=!strcmp(reason,"lease_requested");
    bool terminal_event=!strcmp(reason,"input_outcome") || !strcmp(reason,"input_recovered");
    bool bind=!strcmp(reason,"input_begin") || !strcmp(reason,"input_connected") || !strcmp(reason,"input_offer_available");
    if(!next || strcmp(replay_part(next,0),reason) || count!=json_object_get_uint64(json_object_array_get_idx(next,1)) ||
       !replay_identity(x,replay_part(next,2),id,bind) ||
       (lease ? !replay_identity(x,replay_part(next,3),detail,true) :
        !terminal_event && strcmp(replay_part(next,3),detail?detail:""))) {
        replay_stop(x,reason);
        return false;
    }
    x->replay_cursor++;
    return true;
}

static bool replay_offer(HhExchange *x,const json_object *offer,unsigned source)
{
    if(!x->replay) return true;
    json_object *next=replay_next(x);
    json_object *expected=next?member(member(x->replay,"offers"),replay_part(next,2)):NULL;
    if(!expected || strcmp(field(expected,"strategy_id"),field(offer,"strategy_id")) ||
       strcmp(field(expected,"engine"),hh_worker_name(source))) {
        replay_stop(x,"offer_strategy");
        return false;
    }
    return true;
}

static bool replay_outcome(HhExchange *x,const json_object *result)
{
    if(!x->replay) return true;
    const char *id=field(result,"attempt_id");
    json_object *expected=member(member(x->replay,"outcomes"),field(x->replay_reverse,id));
    if(!expected || strcmp(field(expected,"outcome"),field(result,"outcome")) ||
       strcmp(field(expected,"candidate_id"),field(result,"candidate_id")) ||
       strcmp(field(expected,"ledger_sha256"),field(member(result,"development"),"ledger_sha256")) ||
       !json_object_equal(member(expected,"eligible"),member(result,"eligible")) ||
       !json_object_equal(member(expected,"margin_cents"),member(result,"margin_cents"))) {
        replay_stop(x,"candidate_or_ledger");
        return false;
    }
    json_object *development=member(expected,"development");
    const json_object *actual=member(result,"development");
    if(development) {
        json_object_object_foreach(development,key,value) {
            if(!json_object_equal(value,member(actual,key))) {replay_stop(x,"development_observation");return false;}
        }
    }
    return true;
}

static bool replay_post(HhExchange *x,const char *prefix,const char *id)
{
    if(!x->replay) return true;
    json_object *next=replay_next(x);
    return next && !strncmp(replay_part(next,0),prefix,strlen(prefix)) &&
           replay_identity(x,replay_part(next,2),id,false);
}

static bool trace_schedule(HhExchange *x,const char *reason,unsigned count,const char *id,const char *detail)
{
    if(!x->registered_study || !count) return true;
    if(x->replay && !x->replay_diverged && !replay_next(x)) return true;
    if(!replay_event(x,reason,count,id,detail)) return false;
    if(x->trace_rows && json_object_array_length(x->trace_rows)>=128 && !checkpoint_trace(x,true)) {x->trace_lost+=count;return true;}
    if(!x->trace_rows) {x->trace_rows=json_object_new_array();x->trace_since=time(NULL);}
    json_object *row=json_object_new_array_ext(detail?5:4);
    if(!x->trace_rows || !row) {json_object_put(row);x->trace_lost+=count;return true;}
    struct timespec t;clock_gettime(CLOCK_REALTIME,&t);
    json_object_array_add(row,json_object_new_int64((int64_t)t.tv_sec*1000000000+t.tv_nsec));
    json_object_array_add(row,json_object_new_string(reason));
    json_object_array_add(row,json_object_new_int64(count));
    json_object_array_add(row,id && *id?json_object_new_string(id):NULL);
    if(detail) json_object_array_add(row,json_object_new_string(detail));
    if(json_object_array_add(x->trace_rows,row)<0) {json_object_put(row);x->trace_lost+=count;return true;}
    x->trace_sequence++;
    if(!checkpoint_trace(x,false)) {
        x->trace_sequence--;x->trace_lost+=count;
        json_object_array_del_idx(x->trace_rows,json_object_array_length(x->trace_rows)-1,1);
    }
    return true;
}
static bool trace_poll(HhExchange *x,const char *reason,unsigned count,const char *id)
{
    return trace_schedule(x,reason,count,id,NULL);
}
static bool trace_bits(HhExchange *x,const char *reason,const char *id,uint64_t value)
{
    if(!x->registered_study) return true;
    char bits[17];
    snprintf(bits,sizeof bits,"%016" PRIx64,value);
    return trace_schedule(x,reason,1,id,bits);
}
bool hh_rule_match(const json_object *hint_rule,const json_object *rule)
{
    return hint_rule && rule && json_object_equal((json_object *)hint_rule,(json_object *)rule);
}
bool hh_match(const json_object *hint,json_object *strategy)
{
    return hh_rule_match(member(hint,"strategy"),strategy);
}
bool hh_allows(const MgenHints *hints,const char *mode)
{
    int m=index_of(mode,modes,4);
    return hints && hints->exchange && m>=0 && (hints->exchange->enabled & (1u<<m));
}
static bool annual_offer_profile(json_object *development, char *profile, size_t capacity)
{
    json_object *years=member(development,"years");
    if(!json_object_is_type(years,json_type_array)) return false;
    const size_t count=json_object_array_length(years);
    if(count>HH_MAX_YEARS) return false;
    double magnitude=0;
    for(size_t i=0;i<count;++i)
        magnitude+=fabs(json_object_get_double(member(json_object_array_get_idx(years,i),"net_cents")));
    size_t offset=0;
    for(size_t i=0;i<count;++i) {
        json_object *row=json_object_array_get_idx(years,i), *net=member(row,"net_cents");
        const int year=json_object_get_int(member(row,"year"));
        if(year<1 || year>9999) return false;
        const double value=net?json_object_get_double(net):0;
        const int band=net?hh_offer_net_band(value,magnitude):'?';
        const int length=snprintf(profile+offset,capacity-offset,"%04d%c%c",year,band,net && value>0?'+':'-');
        if(length<0 || (size_t)length>=capacity-offset) return false;
        offset+=(size_t)length;
    }
    const int length=snprintf(profile+offset,capacity-offset,":%u:%u",hh_offer_activity_band(years),hh_offer_risk_band(development));
    return length>=0 && (size_t)length<capacity-offset;
}

HhSubmitResult hh_offer(MgenHints *hints,json_object *descriptor,const char *strategy_id,int64_t margin,
                        bool eligible,json_object *development,json_object *executable)
{
    if(hh_legacy(hints)) {
        if(!eligible || margin<0 || !descriptor) return HH_SUBMIT_REJECTED;
        json_object *response=legacy_request(hints->legacy,"offer",descriptor,margin);
        if(!response) return HH_SUBMIT_RETRY;
        json_object_put(response);
        return HH_SUBMIT_QUEUED;
    }
    HhExchange *x=hints->exchange;
    if(!x || !x->enabled || !digest(strategy_id) || !descriptor || !development || !executable) return HH_SUBMIT_REJECTED;
    const char *side=field(descriptor,"direction"),*entry=field(member(descriptor,"entry"),"kind"),*exit=field(member(descriptor,"exit"),"kind");
    if(!*side || !*entry || !*exit) return HH_SUBMIT_REJECTED;
    char family[112];
    int n=snprintf(family,sizeof family,"%c:%s:%s:%s",eligible?'E':'F',side,entry,exit);
    if(n<0 || (size_t)n>=sizeof family) return HH_SUBMIT_REJECTED;
    unsigned measured=(unsigned)json_object_get_int(member(development,"measured_years"));
    const bool trade_known=member(development,"trade_deficit_ppm")!=NULL, risk_known=member(development,"drawdown_excess_ppm")!=NULL;
    double risk=risk_known?json_object_get_double(member(development,"drawdown_excess_ppm")):-1;
    double trades=trade_known?json_object_get_double(member(development,"trade_deficit_ppm")):-1;
    char profile[sizeof x->slots[0].annual_profile]={0};
    const bool profiled=annual_offer_profile(development,profile,sizeof profile);
#ifdef MVGP
    if(pthread_mutex_trylock(&x->lock)) return HH_SUBMIT_RETRY;
#else
    pthread_mutex_lock(&x->lock);
#endif
    HhSubmitResult result=HH_SUBMIT_RETRY;
    if(!*x->routing_scope) goto done;
    size_t same=HH_FAMILIES,vacant=HH_FAMILIES,oldest=HH_FAMILIES,oldest_family=HH_FAMILIES;
    size_t available=HH_FAMILIES,available_family=HH_FAMILIES;
    for(size_t i=0;i<HH_FAMILIES;i++) {
        OfferSlot *seen=&x->slots[i];
        const bool same_family=!strcmp(seen->family,family);
        if(same_family && !strcmp(seen->last_id,strategy_id)) {
            result=HH_SUBMIT_DUPLICATE;
            goto done;
        }
        if(!seen->family[0] && vacant==HH_FAMILIES) vacant=i;
        if(same_family && profiled && !strcmp(seen->annual_profile,profile)) same=i;
        if(seen->sending) continue;
        if(same_family) {
            if(oldest_family==HH_FAMILIES || seen->updated<x->slots[oldest_family].updated) oldest_family=i;
            if(!seen->body && (available_family==HH_FAMILIES || seen->updated<x->slots[available_family].updated))
                available_family=i;
        }
        if(oldest==HH_FAMILIES || seen->updated<x->slots[oldest].updated) oldest=i;
        if(!seen->body && (available==HH_FAMILIES || seen->updated<x->slots[available].updated)) available=i;
    }
    size_t slot;
    if(same!=HH_FAMILIES) slot=same;
    else if(vacant!=HH_FAMILIES) slot=vacant;
    else if(available_family!=HH_FAMILIES) slot=available_family;
    else if(available!=HH_FAMILIES) slot=available;
    else if(oldest_family!=HH_FAMILIES) slot=oldest_family;
    else slot=oldest;
    if(slot==HH_FAMILIES) goto done;
    OfferSlot *p=&x->slots[slot];
    if(same!=HH_FAMILIES && (
       (p->measured==measured && p->margin>=margin && p->trade_deficit==trades && p->risk_deficit==risk) ||
       (p->measured==measured && risk>=0 && p->risk_deficit>=0 && trades>=0 && p->trade_deficit>=0 &&
        p->margin>=margin && p->trade_deficit<=trades && p->risk_deficit<=risk))) {
        result=HH_SUBMIT_REJECTED;
        goto done;
    }
    json_object *offer=json_object_new_object();
    if(!offer) goto done;
    char key[320],id[65];
    snprintf(key,sizeof key,"hh-offer/2:%s:%s:%s:%s:%c",x->generation,x->routing_scope,hh_worker_name(x->source),strategy_id,eligible?'E':'F');
    hash_string(key,id);
    add_string(offer,"schema","hh-offer/2");
    add_string(offer,"role","development");add_string(offer,"scope",x->routing_scope);
    add_string(offer,"context",x->context);
    add_string(offer,"generation",x->generation);
    add_string(offer,"offer_id",id);
    add_string(offer,"strategy_id",strategy_id);
    add_string(offer,"archive",eligible?"elite":"frontier");
    json_object *transport_descriptor=NULL;
    if(x->source>=HH_MVGP_FIRST && !x->registered_study &&
       (member(member(member(descriptor,"entry"),"signal"),"formula") ||
        member(member(member(descriptor,"exit"),"signal"),"formula"))) {
        if(json_object_deep_copy(descriptor,&transport_descriptor,NULL)!=0) {
            json_object_put(transport_descriptor);
            json_object_put(offer);
            goto done;
        }
        const char *const roles[]={"entry","exit"};
        for(size_t i=0;i<sizeof roles/sizeof *roles;i++) {
            json_object *signal=member(member(transport_descriptor,roles[i]),"signal");
            if(signal) json_object_object_del(signal,"formula");
        }
    } else transport_descriptor=json_object_get(descriptor);
    json_object_object_add(offer,"strategy",transport_descriptor);
    json_object_object_add(offer,"margin_cents",json_object_new_int64(margin));
    json_object_object_add(offer,"development",json_object_get(development));
    json_object_object_add(offer,"executable",json_object_get(executable));
    bool oversize;
    char *body=wire_result(offer,&oversize);
    json_object_put(offer);
    if(!body) {
        if(oversize) {
            x->oversize++;
            result=HH_SUBMIT_REJECTED;
        }
        goto done;
    }
    if(p->body) {
        free(p->body);x->coalesced++;
        x->queued_profiles_replaced+=same==HH_FAMILIES;
    }
    x->complementary_offers+=profiled && same==HH_FAMILIES && oldest_family!=HH_FAMILIES;
    p->body=body; p->margin=margin; p->measured=measured; p->trade_deficit=trades; p->risk_deficit=risk; p->updated=time(NULL);
    strcpy(p->family,family); strcpy(p->last_id,strategy_id);
    strcpy(p->annual_profile,profiled?profile:"");
    pthread_cond_signal(&x->wake);
    result=HH_SUBMIT_QUEUED;
done:
    pthread_mutex_unlock(&x->lock);
    return result;
}
static bool outcome_path(char path[PATH_MAX],const char *directory,const char *id)
{
    int n=snprintf(path,PATH_MAX,"%s/%s",directory,id);
    return directory[0] && uuid(id) && n>0 && n<PATH_MAX;
}
static bool save_outcome(const Job *job,const char *body)
{
    char path[PATH_MAX];
    return body && outcome_path(path,job->outbox,job->attempt.attempt_id) && gp_write_atomic(path,body,strlen(body));
}
static bool quarantine_outcome(const Job *job,long error)
{
    char src[PATH_MAX],dest[PATH_MAX];
    if(!outcome_path(src,job->outbox,job->attempt.attempt_id)) return false;
    int n=snprintf(dest,sizeof dest,"%s.http-%ld",src,error);
    if(n<=0 || (size_t)n>=sizeof dest) return false;
    if(rename(src,dest) && (errno!=ENOENT || access(dest,F_OK))) return false;
    int dir=open(job->outbox,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(dir<0) return false;
    bool ok=fsync(dir)==0;
    return close(dir)==0 && ok;
}
static bool recover_outcomes(HhExchange *x,const char *scope)
{
    if(x->outbox[0] && !x->recovery_pending && !strcmp(x->routing_scope,scope)) return true;
    int n=snprintf(x->outbox,sizeof x->outbox,"%s/hh-outcomes-%s",x->directory,scope);
    if(n<=0 || (size_t)n>=sizeof x->outbox || (mkdir(x->outbox,0700) && errno!=EEXIST)) return false;
    DIR *dir=opendir(x->outbox);
    if(!dir) return false;
    struct dirent *entry;bool ok=true;size_t slot=0;
    x->recovery_pending=false;
    while((entry=readdir(dir))) {
        if(!uuid(entry->d_name)) continue;
        bool loaded=false;
        for(size_t i=0;i<HH_JOBS;i++) if(!strcmp(x->jobs[i].attempt.attempt_id,entry->d_name)) {loaded=true;break;}
        if(loaded) continue;
        while(slot<HH_JOBS && *x->jobs[slot].attempt.attempt_id) slot++;
        if(slot==HH_JOBS) {x->recovery_pending=true;break;}
        char path[PATH_MAX];
        if(!outcome_path(path,x->outbox,entry->d_name)) {ok=false;break;}
        json_object *event=json_object_from_file(path);
        Job *job=&x->jobs[slot];
        ok=event && !strcmp(field(event,"attempt_id"),entry->d_name) && !strcmp(field(event,"schema"),"hh-outcome/2");
        if(ok) ok=replay_outcome(x,event) && (job->outcome=wire(event))!=NULL;
        json_object_put(event);
        if(!ok) break;
        strcpy(job->attempt.attempt_id,entry->d_name);
        strcpy(job->outbox,x->outbox);
        job->claimed=true;job->durable=true;
        if(x->registered_study) {
            char outcome_sha[65];
            hash_string(job->outcome,outcome_sha);
            trace_schedule(x,"input_recovered",1,job->attempt.attempt_id,outcome_sha);
        }
    }
    closedir(dir);return ok;
}
static void release_job(HhExchange *x,Job *job)
{
    if(*job->attempt.attempt_id) trace_poll(x,"input_released",1,job->attempt.attempt_id);
    free(job->reservation);free(job->outcome);
    json_object_put(job->selected);json_object_put(job->donor_observation);*job=(Job){0};
}
static bool record_unfinished(const Job *job)
{
    json_object *event=json_object_new_object();
    if(!event) return false;
    add_string(event,"schema","hh-outcome/2");add_string(event,"attempt_id",job->attempt.attempt_id);
    add_string(event,"offer_id",job->attempt.offer_id);add_string(event,"mode",job->attempt.mode);
    add_string(event,"outcome","abandoned");
    if(job->attempt.component_id[0]) {
        add_string(event,"component_sha256",job->attempt.component_id);
        add_string(event,"component_role",job->attempt.component_role);
    }
    json_object_object_add(event,"eligible",json_object_new_boolean(false));
    bool ok=save_outcome(job,json_object_to_json_string_ext(event,JSON_C_TO_STRING_PLAIN));
    json_object_put(event);return ok;
}
static void component_identity(json_object *event,const json_object *selection)
{
    const char *role=field(selection,"component_role"),*id=field(selection,"component_sha256");
    if(digest(id) && (!strcmp(role,"entry") || !strcmp(role,"exit") || hh_subtree(selection,role))) {
        add_string(event,"component_sha256",id);
        add_string(event,"component_role",role);
    }
}
json_object *hh_subtree(const json_object *offer,const char *role)
{
    if(!role || strlen(role)>=sizeof ((HhAttempt *)0)->component_role) return NULL;
    const char *path=strchr(role,':');
    if(!path || !path[1] || strspn(path+1,"01")!=strlen(path+1)) return NULL;
    const char *side=!strncmp(role,"entry:",6)?"entry":!strncmp(role,"exit:",5)?"exit":NULL;
    if(!side) return NULL;
    json_object *node=member(member(member(member(offer,"strategy"),side),"signal"),"expression");
    for(path++;node && *path;path++) {
        json_object *args=member(node,"args");
        if(!json_object_is_type(args,json_type_array)) return NULL;
        node=json_object_array_get_idx(args,(size_t)(*path-'0'));
    }
    return json_object_is_type(node,json_type_object)?node:NULL;
}
bool hh_typed_subtree(const json_object *offer,const char *role)
{
    int units=0;
    return hh_expression_units(hh_subtree(offer,role),0,&units);
}
static bool graft_node(json_object *node,json_object *donor,int units,int depth)
{
    if(depth>48) return false;
    json_object *args=member(node,"args");
    for(size_t i=0;args && i<json_object_array_length(args);i++) {
        json_object *old=json_object_array_get_idx(args,i);
        int old_units;
        if(!json_object_is_type(old,json_type_object)) continue;
        if(hh_expression_units(old,0,&old_units) && old_units==units && !json_object_equal(old,donor)) {
            json_object *copy=NULL;
            if(json_object_deep_copy(donor,&copy,NULL)!=0) return false;
            if(json_object_array_put_idx(args,i,copy)==0) return true;
            json_object_put(copy);return false;
        }
        if(graft_node(old,donor,units,depth+1)) return true;
    }
    return false;
}
json_object *hh_graft_subtree(const json_object *offer,const json_object *host)
{
    const char *role=field(offer,"component_role");
    json_object *donor=hh_subtree(offer,role),*child=NULL;
    int units;
    if(!host || !hh_expression_units(donor,0,&units) || json_object_deep_copy((json_object *)host,&child,NULL)!=0) return NULL;
    json_object *signal=member(member(child,!strncmp(role,"entry:",6)?"entry":"exit"),"signal");
    json_object *root=member(signal,"expression");
    if(root && graft_node(root,donor,units,0)) {
        const char *description=json_object_to_json_string_ext(root,JSON_C_TO_STRING_PLAIN);
        if(description && strlen(description)<=2000) {add_string(signal,"formula",description);return child;}
    }
    json_object_put(child);return NULL;
}
enum LeaseRequest { LEASE_REQUESTED, LEASE_QUEUE_FULL, LEASE_REQUEST_ERROR };

static const json_object *repair_observation(const json_object *offer)
{
    const json_object *clarified=member(offer,"receiver_clarification");
    return clarified?clarified:member(offer,"development");
}

static const char *repair_axis_name(enum HhRepair axis)
{
    switch(axis) {
        case HH_REPAIR_PROFIT: return "profit";
        case HH_REPAIR_ACTIVITY: return "activity";
        case HH_REPAIR_RISK: return "drawdown";
        case HH_REPAIR_COST: return "cost";
        case HH_REPAIR_STABILITY: return "stability";
        default: return NULL;
    }
}

typedef struct {
    int64_t worst;
    uint32_t profitable,losing;
} RepairYears;

static bool repair_years(const json_object *development,RepairYears *out)
{
    json_object *years=member(development,"years");
    if(!json_object_is_type(years,json_type_array)) return false;
    const size_t count=json_object_array_length(years);
    if(count<2 || count>HH_MAX_YEARS || (int64_t)count!=json_object_get_int64(member(development,"target_years"))) return false;
    *out=(RepairYears){.worst=INT64_MAX};
    int64_t last=0;
    for(size_t i=0;i<count;i++) {
        json_object *row=json_object_array_get_idx(years,i),*year=member(row,"year"),*net=member(row,"net_cents");
        if(!json_object_is_type(year,json_type_int) || !json_object_is_type(net,json_type_int) ||
           json_object_get_int64(year)<=last) return false;
        last=json_object_get_int64(year);
        const int64_t value=json_object_get_int64(net);
        if(value<out->worst) out->worst=value;
        out->profitable+=value>0;
        out->losing+=value<0;
    }
    return true;
}

static bool repair_commission_share(const json_object *development,double *share)
{
    json_object *gross=member(development,"gross_cents"),*fees=member(development,"commission_cents");
    json_object *trades=member(development,"trades");
    if(!json_object_is_type(gross,json_type_int) || !json_object_is_type(fees,json_type_int) ||
       !json_object_is_type(trades,json_type_int) || json_object_get_int64(gross)<=0 ||
       json_object_get_int64(fees)<0 || json_object_get_int64(trades)<=0 ||
       !digest(field(development,"ledger_sha256"))) return false;
    *share=(double)json_object_get_int64(fees)/(double)json_object_get_int64(gross);
    return true;
}

static bool repair_observations_match(const json_object *before,const json_object *after)
{
    const char *labels=field(before,"label_profile");
    if(!json_object_get_boolean(member(before,"complete")) || !json_object_get_boolean(member(after,"complete")) ||
       !digest(labels) || strcmp(labels,field(after,"label_profile"))) return false;
    json_object *from=member(before,"observed_from"),*until=member(before,"observed_until");
    if(!json_object_is_type(from,json_type_int) || !json_object_is_type(until,json_type_int) ||
       json_object_get_int64(from)>=json_object_get_int64(until) || !json_object_equal(from,member(after,"observed_from")) ||
       !json_object_equal(until,member(after,"observed_until"))) return false;
    json_object *original=member(before,"years"),*current=member(after,"years");
    if(!json_object_is_type(original,json_type_array) || !json_object_is_type(current,json_type_array)) return false;
    const size_t count=json_object_array_length(original);
    if(!count || count!=json_object_array_length(current)) return false;
    for(size_t i=0;i<count;i++) {
        json_object *year=member(json_object_array_get_idx(original,i),"year");
        if(!json_object_is_type(year,json_type_int) || !json_object_equal(year,member(json_object_array_get_idx(current,i),"year"))) return false;
    }
    return true;
}

static json_object *repair_measure(enum HhRepair axis,const json_object *observation,const char **metric)
{
    if(axis==HH_REPAIR_COST) {
        double share;
        *metric="commission_over_positive_gross";
        return repair_commission_share(observation,&share)?json_object_new_double(share):NULL;
    }
    if(axis==HH_REPAIR_STABILITY) {
        RepairYears years;
        *metric="worst_annual_net_cents";
        return repair_years(observation,&years)?json_object_new_int64(years.worst):NULL;
    }
    *metric=axis==HH_REPAIR_PROFIT?"profit_deficit_ppm":axis==HH_REPAIR_ACTIVITY?"trade_deficit_ppm":"drawdown_excess_ppm";
    json_object *value=member(observation,*metric);
    return json_object_is_type(value,json_type_int) && json_object_get_int64(value)>=0?json_object_get(value):NULL;
}

static void track_repair(HhExchange *x,const Job *job,const HhAttempt *a,const char *candidate,const char *outcome,
                         bool eligible,const json_object *after,int64_t elapsed)
{
    if(!x->registered_study || !gp_lineage_enabled() || !job->claimed || strcmp(a->mode,"variation")) return;
    enum HhRepair axis=hh_repair(job->selected);
    const char *name=repair_axis_name(axis);
    if(!name) return;
    const json_object *before=repair_observation(job->selected);
    const char *metric;
    json_object *baseline=repair_measure(axis,before,&metric),*measured=NULL;
    if(candidate && digest(candidate) && strcmp(candidate,a->donor_id) && repair_observations_match(before,after))
        measured=repair_measure(axis,after,&metric);
    json_object *receipt=json_object_new_object();
    if(!receipt) {json_object_put(baseline);json_object_put(measured);return;}
    add_string(receipt,"schema","hh-repair-observation/1");
    add_string(receipt,"axis",name);
    add_string(receipt,"metric",metric);
    add_string(receipt,"attempt_id",a->attempt_id);
    add_string(receipt,"offer_id",a->offer_id);
    add_string(receipt,"data_role","development");
    add_string(receipt,"baseline_source",member(job->selected,"receiver_clarification")?"receiver_exact":"donor");
    json_object_object_add(receipt,"baseline",baseline);
    json_object_object_add(receipt,"measured",measured);
    json_object_object_add(receipt,"baseline_ledger_sha256",json_object_get(member(before,"ledger_sha256")));
    json_object_object_add(receipt,"candidate_ledger_sha256",json_object_get(member(after,"ledger_sha256")));
    json_object_object_add(receipt,"elapsed_wall_ns",json_object_new_int64(elapsed));
    const char *const work[]={"scoring_cpu_ns","control_cpu_ns","training_share_wall_ns"};
    for(unsigned i=0;i<sizeof work/sizeof *work;i++)
        json_object_object_add(receipt,work[i],json_object_get(member(after,work[i])));
    json_object_object_add(receipt,"eligible",json_object_new_boolean(eligible));
    if(baseline && measured) {
        bool improved;
        if(axis==HH_REPAIR_COST) improved=json_object_get_double(measured)<json_object_get_double(baseline);
        else {
            const int64_t old=json_object_get_int64(baseline),now=json_object_get_int64(measured);
            improved=axis==HH_REPAIR_STABILITY?now>old:now<old;
        }
        json_object_object_add(receipt,"improved",json_object_new_boolean(improved));
    } else json_object_object_add(receipt,"improved",NULL);
    const GpLineageEvent event={.engine=hh_worker_name(x->source),.generation=x->generation,.context=x->context,
        .event="hh_repair_measured",.operation=a->mode,.strategy=candidate && digest(candidate)?candidate:NULL,
        .donor=a->donor_id,.result=outcome,.observation=receipt};
    gp_lineage_write(&event,0);
    json_object_put(receipt);
}

static Clarification missing_observations(const GpContract *contract,const json_object *development)
{
    Clarification missing={0};
    if(contract->historical_count<=0) return missing;
    const bool complete=json_object_get_boolean(member(development,"complete")) &&
        json_object_get_int64(member(development,"observed_from"))==contract->from &&
        json_object_get_int64(member(development,"observed_until"))==contract->holdout;
    missing.complete_development=!complete ||
        !json_object_is_type(member(development,"profit_deficit_ppm"),json_type_int) ||
        !json_object_is_type(member(development,"trade_deficit_ppm"),json_type_int) ||
        !json_object_is_type(member(development,"drawdown_excess_ppm"),json_type_int);
    missing.drawdown=(contract->drawdown_stages&GP_DD_DEVELOPMENT) &&
        (!complete || !member(development,"drawdown_pct"));
    json_object *years=member(development,"years");
    size_t count=json_object_is_type(years,json_type_array)?json_object_array_length(years):0, pos=0;
    for(int i=0;i<contract->historical_count;i++) {
        const int year=contract->historical_years[i];
        json_object *row=NULL;
        while(pos<count) {
            row=json_object_array_get_idx(years,pos);
            if(json_object_get_int(member(row,"year"))>=year) break;
            ++pos;
        }
        if(json_object_get_int(member(row,"year"))!=year) row=NULL;
        const uint32_t bit=UINT32_C(1)<<i;
        if(contract->historical_cents[i]>=0 && !json_object_is_type(member(row,"net_cents"),json_type_int))
            missing.annual_profit|=bit;
        if(contract->historical_min_trades[i]>0 && !json_object_is_type(member(row,"trades"),json_type_int))
            missing.annual_trades|=bit;
    }
    return missing;
}

static unsigned clarification_count(Clarification request)
{
    return __builtin_popcount(request.annual_profit)+__builtin_popcount(request.annual_trades)+
        request.complete_development+request.drawdown;
}

static json_object *clarification_fields(const GpContract *contract,Clarification items)
{
    json_object *fields=json_object_new_array_ext((int)clarification_count(items));
    if(!fields) return NULL;
    size_t n=0;
    bool ok=!items.complete_development || hh_mask_observation(fields,n++,"development.complete",false);
    if(ok && items.drawdown) ok=hh_mask_observation(fields,n++,"development.max_drawdown",false);
    for(int i=0;ok && i<contract->historical_count;i++) {
        char metric[64];
        const uint32_t bit=UINT32_C(1)<<i;
        if(items.annual_profit&bit) {
            snprintf(metric,sizeof metric,"development.annual_profit.%d",contract->historical_years[i]);
            ok=hh_mask_observation(fields,n++,metric,false);
        }
        if(ok && (items.annual_trades&bit)) {
            snprintf(metric,sizeof metric,"development.annual_trades.%d",contract->historical_years[i]);
            ok=hh_mask_observation(fields,n++,metric,false);
        }
    }
    if(ok) return fields;
    json_object_put(fields);return NULL;
}

static unsigned finish_clarification(HhExchange *x,const Job *job,const json_object *development,int64_t elapsed)
{
    const Clarification requested=job->clarification;
    const unsigned total=clarification_count(requested);
    if(!total) return 0;
    const GpContract *contract=&x->development_contract;
    const Clarification remaining=missing_observations(contract,development);
    Clarification measured={0};
    if(development) measured=(Clarification){
        .annual_profit=requested.annual_profit&~remaining.annual_profit,
        .annual_trades=requested.annual_trades&~remaining.annual_trades,
        .complete_development=requested.complete_development && !remaining.complete_development,
        .drawdown=requested.drawdown && !remaining.drawdown
    };
    const unsigned observed=clarification_count(measured);
    x->clarification_finished++;
    x->clarification_observed+=observed;
    if(elapsed>0) x->clarification_cost_ns+=(uint64_t)elapsed;
    json_object *details=json_object_new_object();
    json_object *wanted=clarification_fields(contract,requested),*obtained=clarification_fields(contract,measured);
    if(details && wanted && obtained) {
        add_string(details,"attempt_id",job->attempt.attempt_id);
        add_string(details,"offer_id",job->attempt.offer_id);
        add_string(details,"status",observed==total?"observed":observed?"partial":"unobserved");
        add_string(details,"budget",*x->family_work?"family_worker_time":"exact_lease");
        json_object_object_add(details,"elapsed_cost_ns",json_object_new_int64(elapsed));
        json_object_object_add(details,"requested",wanted);
        json_object_object_add(details,"observed",obtained);
        json_object_put(x->last_clarification);x->last_clarification=details;
    } else {
        json_object_put(details);json_object_put(wanted);json_object_put(obtained);
    }
    return observed;
}

static enum LeaseRequest request_lease(HhExchange *x,Donor *donor,json_object *offer,unsigned source,unsigned mode,
                                      uint64_t draw,bool retry,Clarification clarification,char attempt[37])
{
    size_t slot=0;
    while(slot<HH_JOBS && *x->jobs[slot].attempt.attempt_id) slot++;
    if(slot==HH_JOBS) return LEASE_QUEUE_FULL;
    Job *job=&x->jobs[slot];
    HhAttempt a={0};
    if(!make_attempt(a.attempt_id)) return LEASE_REQUEST_ERROR;
    a.variation_seed=draw?draw:1;
    a.retry=retry;
    int64_t offered=json_object_get_int64(member(offer,"offered_at"));
    int64_t expires=json_object_get_int64(member(offer,"expires_at"));
    a.observation_weight=offered>0 && expires>offered ?
        1./(1.+fmin(1.,fmax(0.,(double)(time(NULL)-offered)/(double)(expires-offered)))) : 0.;
    strcpy(a.offer_id,field(offer,"offer_id"));strcpy(a.donor_id,field(offer,"strategy_id"));
    strcpy(a.source,hh_worker_name(source));strcpy(a.mode,modes[mode]);
    json_object *event=json_object_new_object();
    if(!event) return LEASE_REQUEST_ERROR;
    add_string(event,"schema","hh-attempt/2");add_string(event,"offer_id",a.offer_id);add_string(event,"attempt_id",a.attempt_id);
    add_string(event,"mode",a.mode);add_string(event,"selector",x->selector);
    if(mode==2) {
        component_identity(event,offer);
        if(!*field(event,"component_sha256")) {json_object_put(event);return LEASE_REQUEST_ERROR;}
        strcpy(a.component_id,field(event,"component_sha256"));
        strcpy(a.component_role,field(event,"component_role"));
    }
    json_object_object_add(event,"propensity",json_object_get(member(offer,"propensity")));
    json_object_object_add(event,"opportunities",json_object_get(member(offer,"opportunities")));
    if(member(offer,"decision")) json_object_object_add(event,"decision",json_object_get(member(offer,"decision")));
    job->reservation=wire(event);json_object_put(event);
    if(!job->reservation) return LEASE_REQUEST_ERROR;
    job->selected=json_object_get(offer);
    job->donor_observation=json_object_get(member(donor->envelope,"development"));
    job->attempt=a;job->clarification=clarification;job->ephemeral=!x->registered_study;donor->uses[mode]++;
    strcpy(attempt,a.attempt_id);
    pthread_cond_signal(&x->wake);
    return LEASE_REQUESTED;
}
bool hh_begin(MgenHints *hints,const json_object *offer,const char *mode,HhAttempt *out)
{
    if(!out) return false;
    memset(out,0,sizeof *out);
    if(!hh_allows(hints,mode) || !offer) return false;
    HhExchange *x=hints->exchange;
#ifdef MVGP
    if(pthread_mutex_trylock(&x->lock)) return false;
#else
    pthread_mutex_lock(&x->lock);
#endif
    bool ok=false;
    for(size_t i=0;i<HH_JOBS;i++) {
        Job *job=&x->jobs[i];
        if(job->selected!=offer || job->claimed || !job->confirmed || time(NULL)>=job->confirmed+HH_LEASE_SECONDS ||
           strcmp(x->routing_scope,field(offer,"scope")) || strcmp(mode,job->attempt.mode)) continue;
        strcpy(job->outbox,x->outbox);
        if(x->replay && !trace_poll(x,"input_claimed",1,job->attempt.attempt_id)) break;
        if(!job->ephemeral && !record_unfinished(job)) {
            x->unconfirmed++;
            if(x->replay) replay_stop(x,"claim_journal");
            break;
        }
        job->claimed=true;
        x->clarification_started+=clarification_count(job->clarification)!=0;
        if(!x->replay) trace_poll(x,"input_claimed",1,job->attempt.attempt_id);
        *out=job->attempt;
        clock_gettime(CLOCK_MONOTONIC,&job->started);
        ok=true;break;
    }
    pthread_mutex_unlock(&x->lock);
    if(ok && !strcmp(x->mode,"placebo")) {
        hh_finish(hints,out,NULL,"placebo",INT64_MIN,false);
        memset(out,0,sizeof *out);
        return false;
    }
    return ok;
}
void hh_finish_observed(MgenHints *hints,const HhAttempt *a,const char *candidate_id,const char *outcome,int64_t margin,bool eligible,json_object *development)
{
    HhExchange *x=hints->exchange;
    const char *reason=NULL;
    if(!strcmp(outcome,"incompatible_subtree")) {reason="subtree_grammar_or_units";outcome="incompatible";}
    if(!strcmp(outcome,"incompatible_label")) {reason="observation_mask_or_profile";outcome="incompatible";}
    if(!x || !a || !uuid(a->attempt_id) || index_of(outcome,terminal,sizeof terminal/sizeof *terminal)<0) return;
    pthread_mutex_lock(&x->lock);
    if(x->replay_diverged || (x->replay && !replay_next(x))) {pthread_mutex_unlock(&x->lock);return;}
    for(size_t i=0;i<HH_JOBS;i++) {
        Job *job=&x->jobs[i];
        if(strcmp(job->attempt.attempt_id,a->attempt_id) || job->outcome) continue;
        json_object *event=json_object_new_object();
        if(!event) break;
        add_string(event,"schema","hh-outcome/2");add_string(event,"attempt_id",a->attempt_id);add_string(event,"offer_id",a->offer_id);
        add_string(event,"mode",a->mode);add_string(event,"outcome",outcome);
        if(reason) add_string(event,"incompatibility",reason);
        if(!strcmp(a->mode,"component")) component_identity(event,job->selected);
        if(candidate_id && digest(candidate_id)) {
            add_string(event,"candidate_id",candidate_id);
            if(!strcmp(a->mode,"component") && digest(a->local_parent) && strcmp(candidate_id,a->local_parent) &&
               strcmp(a->donor_id,a->local_parent)) {
                add_string(event,"local_parent",a->local_parent);
                add_string(event,"local_parent_kind","executable_risk_sha256");
            }
        }
        if(margin!=INT64_MIN) json_object_object_add(event,"margin_cents",json_object_new_int64(margin));
        json_object_object_add(event,"eligible",json_object_new_boolean(eligible));
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC,&now);
        int64_t ns=(int64_t)(now.tv_sec-job->started.tv_sec)*1000000000+now.tv_nsec-job->started.tv_nsec;
        json_object_object_add(event,"elapsed_cost_ns",json_object_new_int64(ns));
        if(!strncmp(x->family_work,"v3:",3) && a->preparation_measured)
            json_object_object_add(event,"preparation_cpu_ns",json_object_new_uint64(a->preparation_cpu_ns));
        if(development) json_object_object_add(event,"development",json_object_get(development));
        if(!replay_outcome(x,event)) {json_object_put(event);break;}
        job->outcome=wire(event);
        if(job->outcome && x->registered_study) {
            char outcome_sha[65];
            hash_string(job->outcome,outcome_sha);
            if(!trace_schedule(x,"input_outcome",1,a->attempt_id,outcome_sha)) {
                free(job->outcome);job->outcome=NULL;json_object_put(event);break;
            }
        }
        const char *labels=hh_label_profile();
        const bool same_observation=labels && !strcmp(a->mode,"exact") && candidate_id && !strcmp(candidate_id,a->donor_id) &&
           (!strcmp(outcome,"evaluated") || !strcmp(outcome,"retained") || !strcmp(outcome,"trained")) &&
           !strcmp(field(development,"label_profile"),labels);
        const unsigned observed=job->outcome?finish_clarification(x,job,same_observation?development:NULL,ns):0;
        if(observed && same_observation && !clarification_count(missing_observations(&x->development_contract,development))) {
            int source=worker_index(a->source);
            if(source>=0) for(unsigned slot=0;slot<HH_LOCAL;slot++) {
                json_object *donor=x->donors[source][slot].envelope;
                if(!strcmp(a->offer_id,field(donor,"offer_id")) && !strcmp(a->donor_id,field(donor,"strategy_id")) &&
                   hh_repair(donor)==HH_REPAIR_CLARIFY)
                    json_object_object_add(donor,"receiver_clarification",json_object_get(development));
            }
        }
        if(job->outcome && x->registered_study && gp_lineage_enabled() && !member(event,"candidate_id") &&
           (!strcmp(outcome,"no_variation") || !strcmp(outcome,"incompatible") || !strcmp(outcome,"no_budget"))) {
            json_object *details=json_object_new_object();
            if(details) {
                add_string(details,"attempt_id",a->attempt_id);
                add_string(details,"offer_id",a->offer_id);
                json_object_object_add(details,"elapsed_wall_ns",json_object_new_int64(ns));
                json_object_object_add(details,"donor_selection_probability",json_object_get(member(job->selected,"propensity")));
                json_object_object_add(details,"proposal_probability",NULL);
                GpLineageEvent opportunity={.engine=hh_worker_name(x->source),.generation=x->generation,.context=x->context,
                    .event="no_proposal",.operation=a->mode,.donor=a->donor_id,.result=reason?reason:outcome,.observation=details};
                gp_lineage_write(&opportunity,0);
                json_object_put(details);
            }
        }
        json_object_put(event);
        job->durable=job->outcome && (job->ephemeral || save_outcome(job,job->outcome));
        if(job->durable) track_repair(x,job,a,candidate_id,outcome,eligible,development,ns);
        if(job->durable && job->lease_error && (job->ephemeral || quarantine_outcome(job,job->lease_error))) {
            x->quarantined++;
            release_job(x,job);
        }
        pthread_cond_signal(&x->wake);
        break;
    }
    pthread_mutex_unlock(&x->lock);
}
void hh_finish(MgenHints *hints,const HhAttempt *a,const char *candidate_id,const char *outcome,int64_t margin,bool eligible)
{
    hh_finish_observed(hints,a,candidate_id,outcome,margin,eligible,NULL);
}
void hh_pair_started(MgenHints *hints)
{
    HhExchange *x=hints->exchange;if(!x)return;
    pthread_mutex_lock(&x->lock);++x->pairs[0];pthread_mutex_unlock(&x->lock);
}
void hh_pair_finished(MgenHints *hints,bool guided,bool local)
{
    HhExchange *x=hints->exchange;if(!x)return;
    pthread_mutex_lock(&x->lock);++x->pairs[guided?(local?1:2):(local?3:4)];pthread_mutex_unlock(&x->lock);
}
typedef struct {
    HhChannel wire;
    int fd;
    const atomic_bool *stopping, *reconnect;
    int64_t deadline;
    const atomic_int_fast64_t *close_at;
} HhLink;

static int64_t clock_millis(clockid_t clock)
{
    struct timespec now;
    if (clock_gettime(clock, &now)) return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int64_t network_millis(void)
{
    return clock_millis(CLOCK_MONOTONIC);
}

static bool link_wait(const HhLink *link, short event, int64_t until)
{
    struct pollfd ready = {.fd = link->fd, .events = event};
    if (link->deadline && link->deadline < until) until = link->deadline;
    while ((!link->stopping || !atomic_load(link->stopping)) &&
           (!link->reconnect || !atomic_load(link->reconnect))) {
        const int64_t closing = link->close_at ? atomic_load(link->close_at) : 0;
        if (closing && closing < until) until = closing;
        const int64_t now = network_millis();
        if (now < 0 || now >= until) return false;
        const int wait = (until - now) < 250 ? (int)(until - now) : 250;
        int result = poll(&ready, 1, wait);
        if (result > 0) return (ready.revents & event) != 0;
        if (result < 0 && errno != EINTR) return false;
    }
    return false;
}

static bool link_transfer(const HhLink *link, void *data, size_t size, bool writing, int seconds)
{
    const int64_t now = network_millis();
    if (now < 0) return false;
    const int64_t until = now + 1000 * seconds;
    size_t at = 0;
    while (at < size && link_wait(link, writing ? POLLOUT : POLLIN, until)) {
        ssize_t count = writing ? send(link->fd, (const unsigned char *)data + at, size - at, MSG_NOSIGNAL)
            : recv(link->fd, (unsigned char *)data + at, size - at, 0);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (count <= 0) return false;
        at += (size_t)count;
    }
    return at == size;
}

static bool link_send(HhLink *link, unsigned kind, const void *body, size_t size)
{
    size_t length;
    unsigned char *data = hh_wire_encode(&link->wire, kind, body, size, &length);
    bool sent = data && link_transfer(link, data, length, true, 12);
    free(data);
    return sent;
}

static bool link_receive(HhLink *link, HhWirePacket *packet, int seconds)
{
    unsigned char header[HH_WIRE_HEADER];
    if (!link_transfer(link, header, sizeof header, false, seconds)) return false;
    const size_t length = hh_wire_frame(header);
    if (!length) return false;
    unsigned char *frame = malloc(length);
    if (!frame) return false;
    memcpy(frame, header, sizeof header);
    bool received = link_transfer(link, frame + sizeof header, length - sizeof header, false, 12) &&
        hh_wire_decode(&link->wire, frame, length, packet);
    free(frame);
    return received;
}

static void link_close(HhLink *link)
{
    if (link->fd >= 0) close(link->fd);
    OPENSSL_cleanse(&link->wire, sizeof link->wire);
    link->fd = -1;
}

static unsigned link_status(const HhWirePacket *packet)
{
    if (packet->type != HH_WIRE_RESPONSE || packet->length < 2) return 0;
    const unsigned status = (unsigned)packet->body[0] * 256 + packet->body[1];
    return status >= 100 && status <= 599 ? status : 0;
}

static bool link_connect(HhLink *link, bool study, bool fleet)
{
    (void)study;
    (void)fleet;
    struct sockaddr_in center = {.sin_family = AF_INET, .sin_port = htons(mvgp_worker_config.hints_port)};
    if(inet_pton(AF_INET, mvgp_worker_config.center_host, &center.sin_addr) != 1) return false;
    const struct sockaddr *address = (const struct sockaddr *)&center;
    const socklen_t size = sizeof center;
    link->fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if(link->fd < 0) return false;
    const int yes = 1;
    setsockopt(link->fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
    if (connect(link->fd, address, size) == 0) return true;
    if (errno != EINPROGRESS) return false;
    const int64_t now = network_millis();
    if (now < 0 || !link_wait(link, POLLOUT, now + 8000)) return false;
    int error = 0;
    socklen_t error_size = sizeof error;
    return getsockopt(link->fd, SOL_SOCKET, SO_ERROR, &error, &error_size) == 0 && !error;
}

static bool link_handshake(HhLink *link, bool study, bool fleet, const unsigned char key[HH_WIRE_TAG],
                           const unsigned char *hello, size_t size)
{
    unsigned char challenge[HH_WIRE_CHALLENGE];
    HhWirePacket reply = {0};
    bool connected = link_connect(link, study, fleet) &&
        link_transfer(link, challenge, sizeof challenge, false, 8) && !memcmp(challenge, "MHH1", 4);
    if (connected) {
        memcpy(link->wire.nonce, challenge + 4, HH_WIRE_TAG);
        memcpy(link->wire.key, key, HH_WIRE_TAG);
        connected = link_send(link, HH_WIRE_HELLO, hello, size) &&
            link_receive(link, &reply, 12) && link_status(&reply) == 204 && reply.length == 2;
    }
    free(reply.body);
    if (!connected) link_close(link);
    return connected;
}

static bool link_open(const HhExchange *x, HhLink *link, bool stream)
{
    *link = (HhLink){.fd = -1, .stopping = &x->stopping, .reconnect = stream ? &x->reconnect : NULL};
    unsigned char hello[4096] = {(unsigned char)x->source,
        stream ? HH_WIRE_STREAM : HH_WIRE_WRITER};
    size_t size = 2;
    if (stream) {
        for (size_t i = 0; i < HH_AUTH_FIELDS; ++i) {
            const char *field_value = x->credentials[i];
            const size_t length = field_value ? strlen(field_value) : 0;
            if (length + 2 > sizeof hello - size) return false;
            hello[size++] = (unsigned char)(length >> 8);
            hello[size++] = (unsigned char)length;
            if (length) memcpy(hello + size, field_value, length);
            size += length;
        }
    }
    return link_handshake(link, x->registered_study, x->source >= HH_MVGP_FIRST, x->auth_key, hello, size);
}

static unsigned link_request(const HhExchange *x, HhLink *link, const char *session, unsigned kind,
                             const void *body, size_t length, json_object **result)
{
    if (link->fd < 0 && !link_open(x, link, false)) return 0;
    if (strlen(session) != 36 || length > HH_WIRE_BODY) return 0;
    unsigned char *payload = malloc(36 + length);
    if (!payload) return 0;
    memcpy(payload, session, 36);
    if (length) memcpy(payload + 36, body, length);
    HhWirePacket packet = {0};
    const bool exchanged = link_send(link, kind, payload, 36 + length) && link_receive(link, &packet, 12);
    free(payload);
    const unsigned status = exchanged ? link_status(&packet) : 0;
    if (status && result && packet.length > 2) *result = json_tokener_parse((const char *)packet.body + 2);
    free(packet.body);
    if (!status) link_close(link);
    return status;
}

enum {
    MVHH_QUEUE_LIMIT = 256,
    MVHH_REQUEST_MS = 8000,
    MVHH_CLOSE_MS = 2500,
    MVHH_RETRY_MS = 500,
    MVHH_RENEW_MS = MVHH_LEASE_SECONDS * 1000 / 3,
    MVHH_FENCE_MS = 30000
};

_Static_assert(MVHH_BATCH_SIZE == HH_ADMISSION_MASK * CHAR_BIT, "Admission mask size");

struct MvhhBatch {
    MvhhClient *client;
    MvhhBatch *previous, *next;
    size_t count;
    int64_t renew_at, expires_at;
    unsigned char request[HH_ADMISSION_NONCE + MVHH_BATCH_SIZE * HH_ADMISSION_FINGERPRINT];
    unsigned char grants[HH_ADMISSION_MASK], done[HH_ADMISSION_MASK];
    MvhhDecision decisions[MVHH_BATCH_SIZE];
    bool ready, released;
};

struct MvhhClient {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    pthread_t worker;
    HhLink link;
    MvhhBatch *first, *last;
    size_t queued;
    atomic_int_fast64_t close_at;
    unsigned char key[HH_WIRE_TAG], hello[2 + HH_ADMISSION_IDENTITY];
    bool failed;
};

static bool admission_mask_test(const unsigned char *mask, size_t index)
{
    return (mask[index / CHAR_BIT] & (1u << (index % CHAR_BIT))) != 0;
}

static void admission_mask_set(unsigned char *mask, size_t index)
{
    mask[index / CHAR_BIT] |= 1u << (index % CHAR_BIT);
}

static size_t admission_mask_count(const unsigned char *mask)
{
    size_t count = 0;
    for (size_t i = 0; i < HH_ADMISSION_MASK; i++) count += __builtin_popcount((unsigned)mask[i]);
    return count;
}

static void unlink_admission(MvhhClient *client, MvhhBatch *batch)
{
    if (batch->previous) batch->previous->next = batch->next;
    else client->first = batch->next;
    if (batch->next) batch->next->previous = batch->previous;
    else client->last = batch->previous;
    client->queued--;
}

static void append_admission(MvhhClient *client, MvhhBatch *batch)
{
    batch->next = NULL;
    batch->previous = client->last;
    if (client->last) client->last->next = batch;
    else client->first = batch;
    client->last = batch;
    client->queued++;
}

static void check_admission_deadlines(MvhhClient *client, int64_t now)
{
    if (client->failed || atomic_load(&client->close_at)) return;
    client->failed = now < 0;
    for (MvhhBatch *batch = client->first; !client->failed && batch; batch = batch->next) {
        if (batch->expires_at && (!batch->released || admission_mask_count(batch->done)) &&
            now >= batch->expires_at - MVHH_FENCE_MS) client->failed = true;
    }
    if (client->failed) pthread_cond_broadcast(&client->wake);
}

static MvhhBatch *next_admission(MvhhClient *client, int64_t now, bool closing, unsigned *action)
{
    MvhhBatch *renew = NULL, *request = NULL;
    for (MvhhBatch *batch = client->first; batch;) {
        MvhhBatch *next = batch->next;
        if (batch->released && !admission_mask_count(batch->done)) {
            unlink_admission(client, batch);
            free(batch);
        } else if (!closing && batch->renew_at && batch->renew_at <= now &&
                   (!renew || batch->expires_at < renew->expires_at)) {
            renew = batch;
        } else if (!request && (batch->released || (!closing && !batch->ready))) {
            request = batch;
        }
        batch = next;
    }
    MvhhBatch *batch = renew ? renew : request;
    if (batch) {
        *action = renew ? HH_WIRE_RENEW : batch->released ? HH_WIRE_COMPLETE : HH_WIRE_RESERVE;
        unlink_admission(client, batch);
        append_admission(client, batch);
    }
    return batch;
}

typedef enum { ADMISSION_RECEIVED, ADMISSION_RETRY, ADMISSION_INVALID } AdmissionReply;

static AdmissionReply send_admission(MvhhClient *client, unsigned action, const void *body, size_t size,
                                     unsigned char decisions[MVHH_BATCH_SIZE], size_t count)
{
    const int64_t now = network_millis();
    if (now < 0) return ADMISSION_INVALID;
    HhLink *link = &client->link;
    link->deadline = now + MVHH_REQUEST_MS;
    if (link->fd < 0 && !link_handshake(link, false, true, client->key, client->hello, sizeof client->hello))
        return ADMISSION_RETRY;
    HhWirePacket reply = {0};
    const unsigned status = link_send(link, action, body, size) && link_receive(link, &reply, 12) ? link_status(&reply) : 0;
    AdmissionReply result = ADMISSION_RETRY;
    if (!status) link_close(link);
    else if (status == 200) {
        bool valid = reply.length == count + 2;
        for (size_t i = 0; valid && i < count; i++) valid = reply.body[i + 2] <= MVHH_COMPLETE;
        if (valid) memcpy(decisions, reply.body + 2, count);
        result = valid ? ADMISSION_RECEIVED : ADMISSION_INVALID;
    } else if (status < 500) result = ADMISSION_INVALID;
    free(reply.body);
    return result;
}

static bool apply_admission(MvhhBatch *batch, unsigned action, const unsigned char *mask,
                            const unsigned char *decisions, int64_t started)
{
    if (action == HH_WIRE_RESERVE) {
        if (batch->released) return true;
        for (size_t i = 0; i < batch->count; i++) {
            batch->decisions[i] = (MvhhDecision)decisions[i];
            if (decisions[i] == MVHH_GRANTED) admission_mask_set(batch->grants, i);
        }
        batch->ready = true;
        if (!admission_mask_count(batch->grants)) return true;
    } else {
        for (size_t i = 0, received = 0; i < batch->count; i++) {
            if (!admission_mask_test(mask, i)) continue;
            const unsigned char decision = decisions[received++];
            if (batch->released && !admission_mask_test(batch->done, i)) continue;
            if (action == HH_WIRE_COMPLETE || (batch->released && decision == MVHH_COMPLETE)) {
                if (decision == MVHH_BUSY) return false;
                batch->done[i / CHAR_BIT] &= ~(1u << (i % CHAR_BIT));
            } else if (decision != MVHH_GRANTED) return false;
        }
        if (action == HH_WIRE_COMPLETE) return true;
    }
    batch->renew_at = started + MVHH_RENEW_MS;
    batch->expires_at = started + MVHH_LEASE_SECONDS * 1000;
    return true;
}

static struct timespec admission_time(int64_t millis)
{
    return (struct timespec){.tv_sec = millis / 1000, .tv_nsec = (millis % 1000) * 1000000};
}

static void *admission_worker(void *context)
{
    MvhhClient *client = context;
    pthread_setname_np(pthread_self(), "mvhh-admission");
    int64_t retry_at = 0;
    pthread_mutex_lock(&client->lock);
    for (;;) {
        const int64_t now = network_millis(), lease_now = clock_millis(CLOCK_BOOTTIME);
        const int64_t close_at = atomic_load(&client->close_at);
        if (close_at && (now < 0 || now >= close_at)) break;
        check_admission_deadlines(client, lease_now < 0 || now < 0 ? -1 : lease_now);
        unsigned action = 0;
        MvhhBatch *batch = (close_at || !client->failed) && now >= retry_at ?
            next_admission(client, lease_now, close_at != 0, &action) : NULL;
        if (!batch) {
            if (close_at && now >= retry_at) break;
            if (client->failed && !close_at) pthread_cond_wait(&client->wake, &client->lock);
            else {
                int64_t wake_at = now + 1000;
                if (retry_at > now && retry_at < wake_at) wake_at = retry_at;
                if (close_at && close_at < wake_at) wake_at = close_at;
                const struct timespec wake = admission_time(wake_at);
                pthread_cond_timedwait(&client->wake, &client->lock, &wake);
            }
            continue;
        }
        unsigned char heartbeat[HH_ADMISSION_NONCE + HH_ADMISSION_MASK];
        unsigned char *mask = heartbeat + HH_ADMISSION_NONCE;
        const bool reserve = action == HH_WIRE_RESERVE;
        if (!reserve) {
            memcpy(heartbeat, batch->request, HH_ADMISSION_NONCE);
            memcpy(mask, batch->released ? batch->done : batch->grants, HH_ADMISSION_MASK);
        }
        const size_t count = reserve ? batch->count : admission_mask_count(mask);
        const unsigned char *body = reserve ? batch->request : heartbeat;
        const size_t length = reserve ? HH_ADMISSION_NONCE + count * HH_ADMISSION_FINGERPRINT : sizeof heartbeat;
        unsigned char decisions[MVHH_BATCH_SIZE];
        pthread_mutex_unlock(&client->lock);
        const AdmissionReply reply = send_admission(client, action, body, length, decisions, count);
        pthread_mutex_lock(&client->lock);
        if (reply == ADMISSION_RETRY) retry_at = network_millis() + MVHH_RETRY_MS;
        else if (reply == ADMISSION_INVALID || !apply_admission(batch, action, mask, decisions, lease_now)) {
            client->failed = true;
            retry_at = network_millis() + MVHH_RETRY_MS;
        }
        check_admission_deadlines(client, clock_millis(CLOCK_BOOTTIME));
        pthread_cond_broadcast(&client->wake);
    }
    pthread_mutex_unlock(&client->lock);
    link_close(&client->link);
    return NULL;
}

MvhhClient *mvhh_open(const char *generation, const char *context)
{
    const int slot = hh_mvgp_slot(mvgp_worker_config.worker_id);
    const char *host = mvgp_worker_config.center_host;
    struct in_addr address;
    if (slot < 0 || !uuid(generation) || !digest(context) || !host ||
        inet_pton(AF_INET, host, &address) != 1) return NULL;
    MvhhClient *client = calloc(1, sizeof *client);
    if (!client) return NULL;
    if (!hh_wire_auth_key(mvgp_worker_config.token, client->key) || pthread_mutex_init(&client->lock, NULL))
        goto failed;
    pthread_condattr_t attributes;
    if (pthread_condattr_init(&attributes)) goto unlock;
    bool ready = !pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC) &&
        !pthread_cond_init(&client->wake, &attributes);
    pthread_condattr_destroy(&attributes);
    if (!ready) goto unlock;
    atomic_init(&client->close_at, 0);
    client->link = (HhLink){.fd = -1, .close_at = &client->close_at};
    client->hello[0] = (unsigned char)slot;
    client->hello[1] = HH_WIRE_ADMISSION;
    memcpy(client->hello + 2, generation, 36);
    memcpy(client->hello + 38, context, 64);
    if (!pthread_create(&client->worker, NULL, admission_worker, client)) return client;
    pthread_cond_destroy(&client->wake);
unlock:
    pthread_mutex_destroy(&client->lock);
failed:
    OPENSSL_cleanse(client->key, sizeof client->key);
    free(client);
    return NULL;
}

void mvhh_close(MvhhClient *client)
{
    if (!client) return;
    pthread_mutex_lock(&client->lock);
    atomic_store(&client->close_at, network_millis() + MVHH_CLOSE_MS);
    pthread_cond_broadcast(&client->wake);
    pthread_mutex_unlock(&client->lock);
    pthread_join(client->worker, NULL);
    while (client->first) {
        MvhhBatch *batch = client->first;
        unlink_admission(client, batch);
        free(batch);
    }
    pthread_cond_destroy(&client->wake);
    pthread_mutex_destroy(&client->lock);
    OPENSSL_cleanse(client->key, sizeof client->key);
    free(client);
}

static unsigned char admission_hex(unsigned char digit)
{
    return digit <= '9' ? digit - '0' : digit - 'a' + 10;
}

MvhhBatch *mvhh_reserve(MvhhClient *client, char fingerprints[][65], size_t count)
{
    if (!client || !fingerprints || !count || count > MVHH_BATCH_SIZE) return NULL;
    MvhhBatch *batch = calloc(1, sizeof *batch);
    if (!batch) return NULL;
    bool valid = RAND_bytes(batch->request, HH_ADMISSION_NONCE) == 1;
    for (size_t i = 0; valid && i < count; i++) {
        valid = digest(fingerprints[i]);
        if (!valid) break;
        unsigned char *binary = batch->request + HH_ADMISSION_NONCE + i * HH_ADMISSION_FINGERPRINT;
        for (size_t j = 0; j < HH_ADMISSION_FINGERPRINT; j++)
            binary[j] = (admission_hex(fingerprints[i][2 * j]) << 4) | admission_hex(fingerprints[i][2 * j + 1]);
    }
    if (valid) {
        batch->client = client;
        batch->count = count;
        pthread_mutex_lock(&client->lock);
        valid = !client->failed && !atomic_load(&client->close_at) && client->queued < MVHH_QUEUE_LIMIT;
        if (valid) {
            append_admission(client, batch);
            pthread_cond_broadcast(&client->wake);
        }
        pthread_mutex_unlock(&client->lock);
        if (valid) return batch;
    }
    free(batch);
    return NULL;
}

bool mvhh_wait(MvhhBatch *batch, MvhhDecision decisions[MVHH_BATCH_SIZE], unsigned int timeout_ms)
{
    if (!batch || !decisions) return false;
    MvhhClient *client = batch->client;
    pthread_mutex_lock(&client->lock);
    const int64_t now = network_millis();
    if (timeout_ms && now >= 0) {
        const struct timespec until = admission_time(now + timeout_ms);
        while (!batch->ready && !client->failed && !atomic_load(&client->close_at)) {
            if (pthread_cond_timedwait(&client->wake, &client->lock, &until)) break;
        }
    }
    check_admission_deadlines(client, clock_millis(CLOCK_BOOTTIME));
    const bool ready = batch->ready && !client->failed && !atomic_load(&client->close_at);
    if (ready) memcpy(decisions, batch->decisions, batch->count * sizeof(*decisions));
    pthread_mutex_unlock(&client->lock);
    return ready;
}

bool mvhh_poll(MvhhBatch *batch, MvhhDecision decisions[MVHH_BATCH_SIZE])
{
    return mvhh_wait(batch, decisions, 0);
}

void mvhh_finish(MvhhBatch *batch, const bool done[MVHH_BATCH_SIZE])
{
    if (!batch) return;
    MvhhClient *client = batch->client;
    pthread_mutex_lock(&client->lock);
    if (done && batch->ready) {
        for (size_t i = 0; i < batch->count; i++)
            if (done[i] && admission_mask_test(batch->grants, i)) admission_mask_set(batch->done, i);
    }
    batch->released = true;
    pthread_cond_broadcast(&client->wake);
    pthread_mutex_unlock(&client->lock);
}

bool mvhh_failed(MvhhClient *client)
{
    if (!client) return true;
    pthread_mutex_lock(&client->lock);
    check_admission_deadlines(client, clock_millis(CLOCK_BOOTTIME));
    const bool failed = client->failed;
    pthread_mutex_unlock(&client->lock);
    return failed;
}

bool hh_lineage_required(void)
{
    return false;
}

static bool lineage_stopping(const HhExchange *x)
{
    return atomic_load(&x->stopping) || (x->worker_stopping && *x->worker_stopping);
}

json_object *hh_lineage_state(MgenHints *hints)
{
    HhExchange *x=hints->exchange;
    if(!x || !*x->lineage_path) return NULL;
    struct timespec deadline;
    if(clock_gettime(CLOCK_REALTIME,&deadline)) return NULL;
    deadline.tv_sec+=30;
    char session[64];
    pthread_mutex_lock(&x->lock);
    while((!x->connected || !x->lineage_negotiated) && !lineage_stopping(x) &&
          !pthread_cond_timedwait(&x->wake,&x->lock,&deadline)) {}
    const bool ready=x->connected && x->lineage_negotiated && !lineage_stopping(x);
    snprintf(session,sizeof session,"%s",x->session);
    pthread_mutex_unlock(&x->lock);
    if(!ready) return NULL;
    HhLink link = {.fd = -1};
    json_object *state = NULL;
    unsigned status = link_request(x, &link, session, HH_WIRE_LINEAGE_RESTORE, NULL, 0, &state);
    link_close(&link);
    json_object *cursor = member(state, "cursor");
    if (status != 200 || strcmp(field(state, "schema"), HH_LINEAGE_STATE) ||
        !json_object_is_type(cursor, json_type_int) || json_object_get_int64(cursor) < 0) {
        json_object_put(state);
        state = NULL;
    }
    return state;
}

static void discard_replay_pending(HhExchange *x)
{
    for(unsigned source=0;source<HH_WORKERS;source++) for(unsigned i=0;i<HH_LOCAL;i++) {
        json_object_put(x->replay_pending_offers[source][i]);
        x->replay_pending_offers[source][i]=NULL;
    }
}

static bool replay_availability(HhExchange *x)
{
    if(!x->replay) return true;
    while(!x->replay_diverged) {
        json_object *next=replay_next(x);
        const char *kind=replay_part(next,0),*expected_id=replay_part(next,2);
        if(!strcmp(kind,"input_offer_removed")) {
            const char *actual=field(x->replay_ids,expected_id);
            Donor *removed=NULL;
            for(unsigned source=0;source<HH_WORKERS && !removed;source++) for(unsigned i=0;i<HH_LOCAL;i++) {
                Donor *d=&x->donors[source][i];
                if(*actual && d->trace_available && !strcmp(actual,field(d->envelope,"offer_id"))) {removed=d;break;}
            }
            if(!removed || !trace_poll(x,kind,1,actual)) {replay_stop(x,"missing_removed_offer");return false;}
            json_object_put(removed->envelope);
            *removed=(Donor){0};
            continue;
        }
        if(strcmp(kind,"input_offer_available")) return true;
        if(!x->connected) return false;
        json_object *expected=member(member(x->replay,"offers"),expected_id);
        int source=worker_index(field(expected,"engine"));
        const char *strategy=field(expected,"strategy_id"),*mapped=field(x->replay_ids,expected_id);
        if(source<0 || !digest(strategy)) {replay_stop(x,"missing_expected_offer");return false;}
        json_object **waiting=NULL;
        for(unsigned i=0;i<HH_LOCAL;i++) {
            json_object **offer=&x->replay_pending_offers[source][i];
            if(*offer && !strcmp(field(*offer,"strategy_id"),strategy) &&
               (!*mapped || !strcmp(field(*offer,"offer_id"),mapped))) {waiting=offer;break;}
        }
        if(!waiting) return false;
        unsigned slot=x->incoming_cursor[source]%HH_LOCAL;
        for(unsigned i=0;i<HH_LOCAL && x->donors[source][slot].trace_available;i++) slot=(slot+1)%HH_LOCAL;
        if(x->donors[source][slot].trace_available) {replay_stop(x,"recorded_offer_capacity");return false;}
        json_object *offer=*waiting;
        const char *id=field(offer,"offer_id");
        if(!replay_offer(x,offer,(unsigned)source) || !trace_poll(x,kind,1,id)) return false;
        json_object_object_del(offer,"receiver_clarification");
        if(json_object_get_boolean(member(offer,"reuse_qualified")) && !valid_development_outcome(x,offer,source))
            json_object_object_add(offer,"reuse_qualified",json_object_new_boolean(false));
        Donor *d=&x->donors[source][slot];
        json_object_put(d->envelope);
        *d=(Donor){.envelope=offer,.expires=(time_t)json_object_get_int64(member(offer,"expires_at")),.trace_available=true};
        *waiting=NULL;
        x->incoming_cursor[source]=slot+1;
        x->received++;
        x->acks[source]=json_object_get_int64(member(offer,"seq"));
        x->received_seq[source]=x->acks[source];
        strcpy(x->ack_offers[source],id);
        pthread_cond_signal(&x->wake);
    }
    return false;
}

static void stage_replay_offer(HhExchange *x,json_object *offer,unsigned source,int64_t seq)
{
    if(seq<=x->received_seq[source]) {x->duplicates++;return;}
    json_object **free_slot=NULL;
    for(unsigned i=0;i<HH_LOCAL;i++) {
        json_object **pending=&x->replay_pending_offers[source][i];
        if(!*pending) {if(!free_slot) free_slot=pending;continue;}
        if(json_object_get_int64(member(*pending,"seq"))==seq) {x->duplicates++;return;}
    }
    if(!free_slot) {replay_stop(x,"live_offer_buffer_full");return;}
    *free_slot=json_object_get(offer);
    replay_availability(x);
}

static void reset_session(HhExchange *x)
{
    if(x->connected) trace_poll(x,"input_disconnected",1,x->session);
    x->connected=false;x->ir_negotiated=false;x->catalog_negotiated=false;x->lstm_telemetry_negotiated=false;
    x->lineage_negotiated=false;
    x->relay_binary[0]=0;
    atomic_store(&x->reconnect,false);
    x->session[0]='\0'; x->credits=0;
    memset(x->acks,0,sizeof x->acks); memset(x->received_seq,0,sizeof x->received_seq);
    memset(x->ack_offers,0,sizeof x->ack_offers);
    if(x->replay) discard_replay_pending(x);
    pthread_cond_broadcast(&x->wake);
}
static void accept_line(HhExchange *x)
{
    static const char relay_line[] = ":relay-binary ";
    pthread_mutex_lock(&x->lock);
    if(!strncmp(x->line,":session ",9) && uuid(x->line+9)) {
        reset_session(x);strcpy(x->session,x->line+9);
    } else if(!strncmp(x->line,":scope ",7) && digest(x->line+7)) {
        if(*x->routing_scope && strcmp(x->routing_scope,x->line+7)) {
            for(unsigned i=0;i<HH_WORKERS;i++) for(unsigned j=0;j<HH_LOCAL;j++) {
                if(x->donors[i][j].trace_available)
                    trace_poll(x,"input_offer_removed",1,field(x->donors[i][j].envelope,"offer_id"));
                json_object_put(x->donors[i][j].envelope);x->donors[i][j]=(Donor){0};
            }
            for(size_t j=0;j<HH_FAMILIES;j++) {free(x->slots[j].body);x->slots[j]=(OfferSlot){0};}
            for(size_t j=0;j<HH_JOBS;j++) {
                Job *job=&x->jobs[j];
                if(job->claimed) job->lease_error=409;
                else release_job(x,job);
            }
            x->outbox[0]=0;
            json_object_put(x->source_feedback);x->source_feedback=NULL;
            json_object_put(x->receiver_feedback);x->receiver_feedback=NULL;
        }
        if(recover_outcomes(x,x->line+7)) strcpy(x->routing_scope,x->line+7);
        else {
            x->routing_scope[0]=x->outbox[0]=0;atomic_store(&x->reconnect,true);
        }
    } else if(!strcmp(x->line,":ir hh-ir/2")) {
        x->ir_negotiated=true;
    } else if(!strncmp(x->line,":catalog ",9)) {
        x->catalog_negotiated=!strcmp(x->line+9,x->catalog);
    } else if(!strcmp(x->line,":lstm-telemetry " MGEN_LSTM_TELEMETRY_SCHEMA)) {
        x->lstm_telemetry_negotiated=true;
    } else if(!strcmp(x->line,":lineage " HH_LINEAGE_PROTOCOL)) {
        x->lineage_negotiated=true;
    } else if(*x->expected_relay && !strncmp(x->line,relay_line,sizeof relay_line-1)) {
        const char *observed=x->line+sizeof relay_line-1;
        if(strcmp(observed,x->expected_relay)) {
            reset_session(x);
            atomic_store(&x->reconnect,true);
        } else if(*x->session) strcpy(x->relay_binary,observed);
    } else if(!strcmp(x->line,":ready") && *x->session && *x->routing_scope) {
        bool previously_connected=x->connected;
        x->connected=x->ir_negotiated && x->catalog_negotiated &&
            (!*x->expected_relay || *x->relay_binary);
        if(x->connected!=previously_connected)
            trace_poll(x,x->connected?"input_connected":"input_disconnected",1,x->session);
        if(!x->connected) atomic_store(&x->reconnect,true);
        pthread_cond_broadcast(&x->wake);
    } else if(!strncmp(x->line,":credits ",9)) {
        char *end=NULL;long n=strtol(x->line+9,&end,10);
        if(!*end && n>=0 && n<(1<<HH_WORKERS)) x->credits=(unsigned)n;
    } else if((!strncmp(x->line,":feedback ",10) || !strncmp(x->line,":selector ",10)) && x->connected) {
        bool receiving=x->line[1]=='s';
        json_object **map=receiving?&x->receiver_feedback:&x->source_feedback;
        json_object *row=json_tokener_parse(x->line+10);
        const char *family=field(row,"family");
        int target=worker_index(field(row,receiving?"source":"target")),mode=index_of(field(row,"mode"),modes,4);
        if(*family && strlen(family)<112 && target>=0 && mode>=0 && !strcmp(x->routing_scope,field(row,"scope"))) {
            if(!*map) *map=json_object_new_object();
            if(*map) {
                json_object *edges=member(*map,family);
                if(!edges) {
                    edges=json_object_new_object();
                    if(edges) json_object_object_add(*map,family,edges);
                }
                char edge[16];snprintf(edge,sizeof edge,"%d:%d",target,mode);
                if(edges && json_object_get_int64(member(row,"revision"))>json_object_get_int64(member(member(edges,edge),"revision"))) {
                    json_object_object_add(edges,edge,row);row=NULL;
                }
            }
        }
        json_object_put(row);
    } else if(!strncmp(x->line,"data:",5) && x->connected && (!x->replay || replay_next(x))) {
        struct json_tokener *parser=json_tokener_new_ex(128);
        json_object *o=parser?json_tokener_parse_ex(parser,x->line+5,(int)strlen(x->line+5)):NULL;
        if(parser) json_tokener_free(parser);
        int src=worker_index(field(o,"source"));
        int64_t seq=json_object_get_int64(member(o,"seq")), expiry=json_object_get_int64(member(o,"expires_at"));
        const char *context=field(o,"context");
        const bool exact_context=!strcmp(context,x->context);
        const bool live_fleet=x->source>=HH_MVGP_FIRST && src>=HH_MVGP_FIRST && !x->registered_study && !x->replay;
        if(src>=0 && (x->edge_mask & (hh_edge((unsigned)src,x->source))) && seq>0 && digest(field(o,"offer_id")) && digest(field(o,"strategy_id")) &&
           !strcmp(field(o,"scope"),x->routing_scope) && (exact_context || (live_fleet && digest(context))) &&
           !strcmp(field(o,"schema"),"hh-offer/2") && !strcmp(field(o,"role"),"development") &&
           member(o,"strategy") && expiry>time(NULL)) {
            if(x->replay) {
                stage_replay_offer(x,o,(unsigned)src,seq);
                json_object_put(o);pthread_mutex_unlock(&x->lock);return;
            }
            const char *offer_id=field(o,"offer_id");
            if(seq>x->received_seq[src]) {
                bool known=false;
                for(size_t i=0;i<HH_LOCAL;i++) if(!strcmp(field(o,"offer_id"),field(x->donors[src][i].envelope,"offer_id")) &&
                    !strcmp(field(o,"component_sha256"),field(x->donors[src][i].envelope,"component_sha256"))) known=true;
                if(!known) {
                    Donor *d=&x->donors[src][x->incoming_cursor[src]++%HH_LOCAL];
                    if((d->trace_available && !trace_poll(x,"input_offer_removed",1,field(d->envelope,"offer_id"))) ||
                       !replay_offer(x,o,(unsigned)src) || !trace_poll(x,"input_offer_available",1,offer_id)) {
                        json_object_put(o);pthread_mutex_unlock(&x->lock);return;
                    }
                    json_object_object_del(o,"receiver_clarification");
                    if(!exact_context) {
                        json_object_object_del(o,"reuse_exact_witness");
                        json_object_object_del(o,"development_outcome");
                    }
                    if(json_object_get_boolean(member(o,"reuse_qualified")) && (!exact_context || !valid_development_outcome(x,o,src)))
                        json_object_object_add(o,"reuse_qualified",json_object_new_boolean(false));
                    json_object_put(d->envelope);*d=(Donor){.envelope=o,.expires=(time_t)expiry,.trace_available=x->registered_study};
                    o=NULL;x->received++;
                } else x->duplicates++;
                x->received_seq[src]=seq;
            }
            if(x->registered_study) strcpy(x->ack_offers[src],offer_id);
            x->acks[src]=seq;pthread_cond_signal(&x->wake);
        }
        json_object_put(o);
    }
    pthread_mutex_unlock(&x->lock);
}
static bool accept_control(HhExchange *x, const unsigned char *body, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        if (body[i] == '\n') {
            x->line[x->used] = 0;
            accept_line(x);
            x->used = 0;
        } else if (body[i] != '\r') {
            if (!body[i] || x->used + 1 >= sizeof x->line) return false;
            x->line[x->used++] = (char)body[i];
        }
    }
    return true;
}

static bool accept_hint(HhExchange *x, const unsigned char *body, size_t size)
{
    if (x->used || size + 6 > sizeof x->line || memchr(body, 0, size)) return false;
    memcpy(x->line, "data:", 5);
    memcpy(x->line + 5, body, size);
    x->line[5 + size] = 0;
    accept_line(x);
    return true;
}

static void *receive_records(void *arg)
{
    HhExchange *x = arg;
    while (!atomic_load(&x->stopping)) {
        HhLink link = {.fd = -1};
        x->used = 0;
        if (link_open(x, &link, true)) {
            HhWirePacket packet = {0};
            while (link_receive(&link, &packet, 65)) {
                bool accepted = packet.type == HH_WIRE_CONTROL ? accept_control(x, packet.body, packet.length) :
                    packet.type == HH_WIRE_HINT && accept_hint(x, packet.body, packet.length);
                free(packet.body);
                if (!accepted) break;
            }
            link_close(&link);
        }
        pthread_mutex_lock(&x->lock);
        reset_session(x);
        pthread_mutex_unlock(&x->lock);
        for (int i = 0; i < 4 && !atomic_load(&x->stopping); ++i) sleep(1);
    }
    return NULL;
}
typedef enum {NO_WORK,ACK,RESERVE,FINISH,OFFER,TRACE,LOCAL_OPERATIONS,DEVELOPMENT} WorkKind;
typedef struct {WorkKind kind; unsigned slot,rows,windows; int64_t seq; uint64_t next_cursor; char session[37],id[37],offer_strategy[65],ack_offer[65],scope[65],trace_path[PATH_MAX]; char *body;} Work;

static bool development_finish(HhDevelopment *d,const Work *w,long quarantine)
{
    if(quarantine>=0) {
        char rejected[PATH_MAX];
        int n=snprintf(rejected,sizeof(rejected),"%s.http-%ld",w->trace_path,quarantine);
        if(n<=0 || (size_t)n>=sizeof(rejected) || rename(w->trace_path,rejected)) return false;
        development_mark_loss(d);
    } else {
        if(unlink(w->trace_path) && errno!=ENOENT) return false;
    }
    if(fsync(d->dir)) atomic_fetch_add(&d->spool_errors,1);
    pthread_mutex_lock(&development_lock);
    if(quarantine>=0) atomic_fetch_add(&d->rejected_remote,w->rows);
    else {
        atomic_fetch_sub(&d->files,1);
        atomic_fetch_add(&d->posted_rows,w->rows);
    }
    atomic_fetch_sub(&d->pending_rows,w->rows);
    atomic_fetch_sub(&d->pending_files,1);
    pthread_cond_signal(&d->wake);
    pthread_mutex_unlock(&development_lock);
    return true;
}

static bool development_work(HhExchange *x,Work *w)
{
    HhDevelopment *d=x->development;
    DIR *directory=opendir(d->path);
    if(!directory) return false;
    uint64_t sealed=atomic_load(&d->sealed_until);
    char selected[30]={0};
    struct dirent *item;
    while((item=readdir(directory))) {
        const char *name=item->d_name;
        if(!development_name_rows(name) || name[29] || strtoull(name,NULL,10)>=sealed) continue;
        if(!selected[0] || strcmp(name,selected)<0) memcpy(selected,name,sizeof(selected));
    }
    closedir(directory);
    if(!selected[0] || !development_path(d,selected,w->trace_path)) return false;
    w->rows=development_name_rows(selected);
    json_object *packet=development_packet(x,w->trace_path);
    if(!packet || json_object_get_uint64(member(packet,"start"))!=strtoull(selected,NULL,10) ||
       json_object_array_length(member(packet,"rows"))!=w->rows) {
        json_object_put(packet);
        atomic_fetch_add(&d->spool_errors,1);
        development_finish(d,w,0);
        return false;
    }
    w->body=wire(packet);
    json_object_put(packet);
    return w->body!=NULL;
}
static void feedback_read(HhExchange *x,json_object *row,const char *role)
{
    if(!row || !x->registered_study || !gp_lineage_enabled() || member(row,"_read")) return;
    json_object *details=json_object_new_object();
    if(!details) return;
    const char *const fields[]={"scope","revision","family","source","target","mode","attempt_id","offer_id","measured_eligible",
                               "measured_samples","measured_elapsed_ns","measured_team_work","n_gain","gain","gain2",
                               "ancestral_gain","ancestral_weight"};
    for(size_t i=0;i<sizeof fields/sizeof *fields;i++)
        json_object_object_add(details,fields[i],json_object_get(member(row,fields[i])));
    GpLineageEvent read={.engine=hh_worker_name(x->source),.generation=x->generation,.context=x->context,
        .event="hh_feedback_read",.operation=role,.observation=details};
    if(gp_lineage_write(&read,0)) json_object_object_add(row,"_read",json_object_new_boolean(true));
    json_object_put(details);
}

static double measured_phase_seconds(json_object *work,const char *name)
{
    json_object *phase=member(work,name);
    double samples=json_object_get_double(member(phase,"samples"));
    double seconds=json_object_get_double(member(phase,"seconds"));
    return samples>0 && isfinite(seconds) && seconds>=0 ? seconds/samples:0;
}

static double selector_effort(json_object *row)
{
    json_object *work=member(row,"measured_team_work");
    if(member(work,"resource_accounting")) return measured_phase_seconds(work,"resource_accounting");
    double samples=json_object_get_double(member(row,"measured_samples"));
    double elapsed=samples>0?json_object_get_double(member(row,"measured_elapsed_ns"))*1e-9/samples:0;
    const double worker=measured_phase_seconds(work,"scoring_cpu")+measured_phase_seconds(work,"control_cpu")+
        measured_phase_seconds(work,"training_wall");
    return measured_phase_seconds(work,"relay_cpu")+fmax(elapsed,worker);
}

static double family_utility(HhExchange *x,const char *family)
{
    json_object *edges=member(x->source_feedback,family);
    if(!edges) return 0.5;
    double eligible=0,samples=0,seconds=0,delayed=0,weight=0;
    json_object_object_foreach(edges,edge,row) {
        (void)edge;
        feedback_read(x,row,"offer_priority");
        eligible+=(double)json_object_get_int64(member(row,"measured_eligible"));
        double observations=json_object_get_double(member(row,"measured_samples"));
        samples+=observations;
        seconds+=selector_effort(row)*observations;
        delayed+=json_object_get_double(member(row,"ancestral_gain"));
        weight+=json_object_get_double(member(row,"ancestral_weight"));
    }
    return ((eligible+1)/(samples+2+seconds))*exp(.5*delayed/(4.+weight));
}
static bool save_lineage_cursor(HhExchange *x,uint64_t offset)
{
    char value[48];
    int n=snprintf(value,sizeof value,"%" PRIu64 " %" PRIu64,x->lineage_base,offset);
    if(n<1 || (size_t)n>=sizeof value || !gp_write_atomic(x->lineage_cursor_path,value,(size_t)n)) return false;
    x->lineage_cursor=offset;
    pthread_cond_broadcast(&x->wake);
    return true;
}

static bool lineage_file_end(HhExchange *x,uint64_t *absolute)
{
    *absolute=x->lineage_base;
    int fd=open(x->lineage_path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0) return errno==ENOENT;
    bool locked=!flock(fd,LOCK_SH);
    struct stat info;
    bool ok=locked && !fstat(fd,&info) && S_ISREG(info.st_mode) && info.st_size>=0 &&
        (uint64_t)info.st_size<=INT64_MAX-x->lineage_base;
    char bytes[4096];
    for(off_t end=ok?info.st_size:0;end>0;) {
        size_t length=end>(off_t)sizeof bytes?sizeof bytes:(size_t)end;
        off_t start=end-(off_t)length;
        ssize_t read;
        do read=pread(fd,bytes,length,start);while(read<0 && errno==EINTR);
        if(read!=(ssize_t)length) {ok=false;break;}
        char *last=memrchr(bytes,'\n',length);
        if(last) {*absolute+=(uint64_t)(start+(last-bytes)+1);break;}
        end=start;
    }
    close(fd);
    return ok;
}

static bool reconcile_lineage_cursor(HhExchange *x,json_object *state)
{
    uint64_t end=0,cursor=json_object_get_uint64(member(state,"cursor"));
    if(!state || !lineage_file_end(x,&end) || cursor<x->lineage_base) return false;
    if(cursor>end) {
        if(end!=x->lineage_base) return false;
        x->lineage_base=cursor;
    }
    return save_lineage_cursor(x,cursor);
}

static bool lineage_pending_end(HhExchange *x,uint64_t *end)
{
    int fd=open(x->lineage_pending,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0) return errno==ENOENT;
    struct stat info;
    json_object *packet=!fstat(fd,&info) && S_ISREG(info.st_mode) && info.st_size>0 && info.st_size<=HH_LIMIT?
        json_object_from_fd_ex(fd,128):NULL;
    close(fd);
    json_object *limit=member(packet,"end");
    const bool valid=json_object_is_type(limit,json_type_int) && json_object_get_int64(limit)>0;
    if(valid && json_object_get_uint64(limit)>*end) *end=json_object_get_uint64(limit);
    json_object_put(packet);
    return valid;
}

bool hh_lineage_flush(MgenHints *hints)
{
    HhExchange *x=hints->exchange;
    if(!x || !*x->lineage_path) return false;
    struct timespec deadline;
    if(clock_gettime(CLOCK_REALTIME,&deadline)) return false;
    deadline.tv_sec+=45;
    pthread_mutex_lock(&x->lock);
    uint64_t last=0;
    bool ok=lineage_file_end(x,&last) && lineage_pending_end(x,&last);
    if(ok && x->lineage_cursor<last) {
        x->lineage_draining=true;
        x->lineage_scan=0;
        pthread_cond_broadcast(&x->wake);
        while(x->lineage_cursor<last && !lineage_stopping(x) &&
              !pthread_cond_timedwait(&x->wake,&x->lock,&deadline)) {}
        x->lineage_draining=false;
        pthread_cond_broadcast(&x->wake);
        ok=x->lineage_cursor>=last;
    }
    pthread_mutex_unlock(&x->lock);
    return ok;
}

bool hh_training_stage(MgenHints *hints,const char *image,size_t length)
{
    HhExchange *x=hints->exchange;
    return x && *x->training_image && length && length<=4*((HH_TRAINING_IMAGE_MAX+2)/3) &&
        gp_write_atomic(x->training_image,image,length);
}

void hh_training_release(MgenHints *hints)
{
    HhExchange *x=hints->exchange;
    if(x && *x->training_image && unlink(x->training_image) && errno!=ENOENT)
        perror("mGen committed study image cleanup");
}

static json_object *load_training_image(const HhExchange *x)
{
    int fd=open(x->training_image,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0) return NULL;
    struct stat info;
    char *data=!fstat(fd,&info) && S_ISREG(info.st_mode) && info.st_size>0 &&
        info.st_size<=4*((HH_TRAINING_IMAGE_MAX+2)/3)?malloc((size_t)info.st_size):NULL;
    size_t found=0;
    while(data && found<(size_t)info.st_size) {
        ssize_t n=read(fd,data+found,(size_t)info.st_size-found);
        if(n<0 && errno==EINTR) continue;
        if(n<=0) break;
        found+=(size_t)n;
    }
    close(fd);
    json_object *image=data && found==(size_t)info.st_size?json_object_new_string_len(data,(int)found):NULL;
    free(data);
    return image;
}

static void local_operations(HhExchange *x,Work *w)
{
    if(access(x->lineage_pending,F_OK)==0) {
        int fd=open(x->lineage_pending,O_RDONLY|O_CLOEXEC);
        json_object *pending=fd>=0?json_object_from_fd_ex(fd,128):NULL;
        if(fd>=0) close(fd);
        uint64_t start=json_object_get_uint64(member(pending,"start")),end=json_object_get_uint64(member(pending,"end"));
        json_object *rows=member(pending,"rows");
        const bool full=!strcmp(field(pending,"schema"),HH_LINEAGE_PROTOCOL);
        if(!pending || (!full && strcmp(field(pending,"schema"),"hh-local-operations/1")) ||
           !json_object_is_type(rows,json_type_array) || end<=start || end>INT64_MAX ||
           strcmp(field(pending,"run"),x->generation) || strcmp(field(pending,"cohort"),x->cohort)) {
            x->lineage_error=true;json_object_put(pending);return;
        }
        if(start==x->lineage_cursor) {
            for(size_t i=0;i<json_object_array_length(rows);i++)
                w->windows+=!strcmp(field(json_object_array_get_idx(rows,i),"event"),"lstm_telemetry");
            if(full ? x->lineage_negotiated : (!w->windows || x->lstm_telemetry_negotiated)) w->body=wire(pending);
            if(w->body) {w->kind=LOCAL_OPERATIONS;w->rows=(unsigned)json_object_array_length(rows);w->next_cursor=end;}
            else x->lineage_error=true;
            json_object_put(pending);return;
        }
        json_object_put(pending);
        if(end>x->lineage_cursor || unlink(x->lineage_pending)) {x->lineage_error=true;return;}
    } else if(errno!=ENOENT) {x->lineage_error=true;return;}
    if(!x->lineage_negotiated) {x->lineage_error=true;return;}
    FILE *file=fopen(x->lineage_path,"r");
    if(!file) {x->lineage_error=errno!=ENOENT;return;}
    json_object *packet=json_object_new_object(),*rows=json_object_new_array();
    if(!packet || !rows || x->lineage_cursor<x->lineage_base || fseeko(file,(off_t)(x->lineage_cursor-x->lineage_base),SEEK_SET)) {
        json_object_put(packet);json_object_put(rows);fclose(file);x->lineage_error=true;return;
    }
    add_string(packet,"schema",HH_LINEAGE_PROTOCOL);
    add_string(packet,"run",x->generation);add_string(packet,"cohort",x->cohort);
    json_object_object_add(packet,"start",json_object_new_uint64(x->lineage_cursor));
    json_object_object_add(packet,"rows",rows);
    char *line=NULL;size_t capacity=0,estimated=0;
    uint64_t end=x->lineage_cursor;
    x->lineage_error=false;
    for(unsigned n=0;n<256;n++) {
        ssize_t bytes=getline(&line,&capacity,file);
        if(bytes<=0 || line[bytes-1]!='\n') break;
        json_tokener *parser=json_tokener_new_ex(128);
        json_object *entry=NULL;
        if(parser && bytes<=INT_MAX) {
            json_tokener_set_flags(parser,JSON_TOKENER_STRICT);
            entry=json_tokener_parse_ex(parser,line,(int)bytes);
            if(json_tokener_get_error(parser)!=json_tokener_success) {
                json_object_put(entry);entry=NULL;
            }
        }
        if(parser) json_tokener_free(parser);
        const char *context=field(entry,"evaluation_context_id");
        if(!json_object_is_type(entry,json_type_object) || strcmp(field(entry,"schema"),"mgen-lineage/1") ||
           strcmp(field(entry,"engine_id"),hh_worker_name(x->source)) || strcmp(field(entry,"generation"),x->generation) ||
           (*context && strcmp(context,x->context)) || (uint64_t)bytes>INT64_MAX-end) {
            x->lineage_error=true;json_object_put(entry);break;
        }
        size_t length;
        if(!json_object_to_json_string_length(entry,JSON_C_TO_STRING_PLAIN,&length) || length>HH_LIMIT-1024) {
            x->lineage_error=true;json_object_put(entry);break;
        }
        if(estimated+length>HH_LIMIT-512) {json_object_put(entry);break;}
        const bool training=!strcmp(field(entry,"event"),"training_applied") &&
            !strcmp(field(member(entry,"observation"),"effect_protocol"),HH_TRAINING_EFFECT);
        json_object *image=training?load_training_image(x):NULL;
        if(training && (!image || estimated+length+(size_t)json_object_get_string_len(image)>HH_LIMIT-1024)) {
            if(!estimated) x->lineage_error=true;
            json_object_put(image);json_object_put(entry);break;
        }
        const bool window=!strcmp(field(entry,"event"),"lstm_telemetry");
        if(json_object_array_add(rows,entry)) {
            x->lineage_error=true;json_object_put(image);json_object_put(entry);break;
        }
        estimated+=length+1;
        w->windows+=window;
        end+=(uint64_t)bytes;
        if(training) {
            json_object_object_add(packet,"training_image",image);
            break;
        }
    }
    if(ferror(file)) x->lineage_error=true;
    free(line);fclose(file);
    if(end>x->lineage_cursor) {
        json_object_object_add(packet,"end",json_object_new_uint64(end));
        if(json_object_array_length(rows)) {
            w->body=wire(packet);
            if(w->body && gp_write_atomic(x->lineage_pending,w->body,strlen(w->body))) {
                w->kind=LOCAL_OPERATIONS;w->rows=(unsigned)json_object_array_length(rows);
                w->next_cursor=end;
            } else {free(w->body);w->body=NULL;x->lineage_error=true;}
        }
    }
    json_object_put(packet);
}
static Work next_work(HhExchange *x,time_t next_offer)
{
    Work w={0};
    if(!x->connected || atomic_load(&x->reconnect)) return w;
    strcpy(w.session,x->session);strcpy(w.scope,x->routing_scope);
    if(x->lineage_draining) {
        if(time(NULL)>=x->lineage_scan) {
            local_operations(x,&w);
            if(w.kind!=LOCAL_OPERATIONS) x->lineage_scan=time(NULL)+1;
        }
        return w;
    }
    replay_availability(x);
    unsigned turn=x->research_turn++%3;
    if(x->registered_study && turn==0 && time(NULL)>=x->trace_scan) {
        DIR *directory=opendir(x->trace_dir);
        if(directory) {
            struct dirent *entry;
            while((entry=readdir(directory))) {
                const char *name=entry->d_name;
                size_t length=strlen(name);
                bool interrupted=length==65 && !strcmp(name+57,".pending") && strncmp(name,x->counter_epoch,36);
                if((length!=57 && !interrupted) || name[36]!='.' || strspn(name+37,"0123456789")!=20) continue;
                int len=snprintf(w.trace_path,sizeof w.trace_path,"%s/%s",x->trace_dir,name);
                if(len<=0 || (size_t)len>=sizeof w.trace_path) continue;
                json_object *packet=json_object_from_file(w.trace_path);
                if(packet) {w.body=wire(packet);json_object_put(packet);}
                if(w.body) {w.kind=TRACE;break;}
            }
            closedir(directory);
        }
        x->trace_scan=time(NULL)+(w.kind==TRACE?0:3);
        if(w.kind==TRACE) return w;
    }
    if(x->lineage_path[0] && turn==1 && time(NULL)>=x->lineage_scan) {
        local_operations(x,&w);
        if(w.kind==LOCAL_OPERATIONS) return w;
        x->lineage_scan=time(NULL)+1;
    }
    for(unsigned i=0;i<HH_WORKERS;i++) if(x->acks[i] && replay_post(x,"input_ack_",x->ack_offers[i])) {
        w.kind=ACK;w.slot=i;w.seq=x->acks[i];
        if(x->registered_study) strcpy(w.ack_offer,x->ack_offers[i]);
        return w;
    }
    bool development=x->development && atomic_load(&x->development->pending_files) && time(NULL)>=x->development_scan;
    if(development && x->research_turn%4==0) {w.kind=DEVELOPMENT;return w;}
    for(unsigned i=0;i<HH_JOBS;i++) {
        unsigned k=(x->job_cursor+i)%HH_JOBS;
        Job *job=&x->jobs[k];
        time_t now=time(NULL);
        if(job->selected && !job->claimed && job->confirmed && now>=job->confirmed+HH_LEASE_SECONDS) {
            release_job(x,job);
            continue;
        }
        if(job->outcome && !job->durable) {
            if(!save_outcome(job,job->outcome)) continue;
            job->durable=true;
        }
        if(job->lease_error) {
            if(job->outcome && (job->ephemeral || quarantine_outcome(job,job->lease_error))) {
                x->quarantined++;
                release_job(x,job);
            }
            continue;
        }
        bool reserve=job->reservation && (!job->confirmed || (job->claimed && !job->outcome && now>=job->confirmed+HH_RENEW_SECONDS));
        const char *message=reserve?job->reservation:job->outcome;
        if(!message || !replay_post(x,reserve?"input_lease_":"input_result_",job->attempt.attempt_id)) continue;
        if(!(w.body=strdup(message))) return w;
        strcpy(w.id,job->attempt.attempt_id);
        w.kind=reserve?RESERVE:FINISH;w.slot=k;x->job_cursor=(k+1)%HH_JOBS;
        return w;
    }
    if(time(NULL)<next_offer || (x->replay && !replay_next(x))) {if(development) w.kind=DEVELOPMENT;return w;}
    bool rank=!strcmp(x->selector,"adaptive") && (x->sent%2);
    int best=-1;double best_utility=-1;
    for(unsigned i=0;i<HH_FAMILIES;i++) {
        unsigned k=(x->family_cursor+i)%HH_FAMILIES;
        if(!x->slots[k].body) continue;
        double utility=rank?family_utility(x,x->slots[k].family):0;
        if(utility>best_utility) {best=(int)k;best_utility=utility;}
        if(!rank) break;
    }
    if(best>=0) {
        w.kind=OFFER;w.slot=(unsigned)best;w.body=x->slots[best].body;x->slots[best].body=NULL;
        x->slots[best].sending=true;
        strcpy(w.offer_strategy,x->slots[best].last_id);
        if(!rank) x->family_cursor=((unsigned)best+1)%HH_FAMILIES;
    } else if(development) w.kind=DEVELOPMENT;
    return w;
}
static unsigned send_work(HhExchange *x, HhLink *link, const Work *work)
{
    static const unsigned operations[] = {
        [OFFER] = HH_WIRE_OFFER, [RESERVE] = HH_WIRE_ATTEMPT, [FINISH] = HH_WIRE_OUTCOME,
        [TRACE] = HH_WIRE_OPPORTUNITIES, [LOCAL_OPERATIONS] = HH_WIRE_LOCAL_OPERATIONS,
        [DEVELOPMENT] = HH_WIRE_LOCAL_OPERATIONS
    };
    if (work->kind == ACK) {
        unsigned char ack[9] = {(unsigned char)work->slot};
        const uint64_t sequence = (uint64_t)work->seq;
        for (size_t i = 0; i < 8; ++i) ack[i + 1] = (unsigned char)(sequence >> (56 - i * 8));
        return link_request(x, link, work->session, HH_WIRE_ACK, ack, sizeof ack, NULL);
    }
    return link_request(x, link, work->session, operations[work->kind], work->body,
                        work->body ? strlen(work->body) : 0, NULL);
}

static void *publish_records(void *arg)
{
    HhExchange *x=arg;
    HhLink link={.fd=-1};
    time_t retry=0,next_offer=0;
    pthread_mutex_lock(&x->lock);
    while(!atomic_load(&x->stopping)) {
        time_t now=time(NULL);
        if(x->development_retry_at && now>=x->development_retry_at) {
            x->development_retry_at=now+5;
            pthread_mutex_unlock(&x->lock);
            development_start(x);
            pthread_mutex_lock(&x->lock);
            continue;
        }
        if(x->trace_since && now>=x->trace_since+5) checkpoint_trace(x,true);
        Work w=now>=retry?next_work(x,next_offer):(Work){0};
        if(!w.kind) {
            struct timespec wake={.tv_sec=now+1};pthread_cond_timedwait(&x->wake,&x->lock,&wake);continue;
        }
        pthread_mutex_unlock(&x->lock);
        if(w.kind==DEVELOPMENT && !development_work(x,&w)) {
            pthread_mutex_lock(&x->lock);
            x->development_scan=time(NULL)+1;
            continue;
        }
        const long code = send_work(x, &link, &w);
        bool ok=code==204,permanent=code==400 || code==412 || code==413 || code==422 || code==423 || code==410;
        bool saved=false;
        if(w.kind==DEVELOPMENT) {
            saved=(ok || permanent) && development_finish(x->development,&w,ok?-1:code);
            if((ok || permanent) && !saved) atomic_fetch_add(&x->development->spool_errors,1);
        }
        pthread_mutex_lock(&x->lock);
        if((code==409 || code==403) && x->connected && !strcmp(w.session,x->session))
            atomic_store(&x->reconnect,true);
        if(w.kind==DEVELOPMENT) {
            free(w.body);
            if(!saved) x->development_scan=time(NULL)+5;
            continue;
        }
        if(w.kind==LOCAL_OPERATIONS) {
            uint64_t journal_end=0;
            bool present=ok && lineage_file_end(x,&journal_end);
            const uint64_t previous_base=x->lineage_base;
            if(present && journal_end<w.next_cursor && journal_end==x->lineage_base) x->lineage_base=w.next_cursor;
            if(present && (journal_end>=w.next_cursor || x->lineage_base==w.next_cursor) && save_lineage_cursor(x,w.next_cursor)) {
                x->lineage_rows+=w.rows;x->lineage_bytes+=strlen(w.body);
                x->lineage_windows+=w.windows;
                x->lineage_error=unlink(x->lineage_pending)!=0 && errno!=ENOENT;
            } else {
                x->lineage_base=previous_base;
                x->lineage_error=true;x->lineage_scan=time(NULL)+5;
            }
        } else if(w.kind==TRACE) {
            if(ok) {
                if(unlink(w.trace_path) && errno!=ENOENT) x->trace_scan=time(NULL)+10;
            } else if(permanent) {
                char rejected[PATH_MAX];
                int length=snprintf(rejected,sizeof rejected,"%s.http-%ld",w.trace_path,code);
                if(length>0 && (size_t)length<sizeof rejected && !rename(w.trace_path,rejected)) x->quarantined++;
                else x->trace_scan=time(NULL)+10;
            }
            else x->trace_scan=time(NULL)+10;
        } else if(w.kind==ACK) {
            if(*w.ack_offer && !strcmp(w.session,x->session) &&
               !trace_poll(x,ok?"input_ack_confirmed":permanent?"input_ack_refused":"input_ack_retry",1,w.ack_offer)) {
                free(w.body);continue;
            }
            if(ok && !strcmp(w.session,x->session) && x->acks[w.slot]==w.seq) x->acks[w.slot]=0;
        } else if(w.kind==OFFER) {
            x->slots[w.slot].sending=false;
            if(ok) x->sent++;
            else if(!permanent && !strcmp(w.scope,x->routing_scope) && !x->slots[w.slot].body && !strcmp(w.offer_strategy,x->slots[w.slot].last_id)) {x->slots[w.slot].body=w.body;w.body=NULL;}
            else if(permanent) {
                x->unconfirmed++;
                if(!strcmp(w.scope,x->routing_scope) && !x->slots[w.slot].body && !strcmp(w.offer_strategy,x->slots[w.slot].last_id))
                    x->slots[w.slot]=(OfferSlot){0};
            }
            next_offer=time(NULL)+1;
        } else {
            Job *job=&x->jobs[w.slot];
            if(strcmp(job->attempt.attempt_id,w.id)) {free(w.body);continue;}
            if(!trace_poll(x,w.kind==RESERVE?(ok?"input_lease_confirmed":permanent?"input_lease_refused":"input_lease_retry"):
                           (ok?"input_result_confirmed":permanent?"input_result_refused":"input_result_retry"),1,w.id)) {
                free(w.body);continue;
            }
            if(permanent) {
                if(code==423) {x->cooldown_count++;trace_poll(x,"cooldown",1,w.id);}
                x->unconfirmed++;
                if(job->claimed) job->lease_error=code;
                else release_job(x,job);
            } else if(ok && w.kind==FINISH) {
                char path[PATH_MAX];
                if(!job->ephemeral && (!outcome_path(path,job->outbox,w.id) || (unlink(path) && errno!=ENOENT))) {
                    x->unconfirmed++;retry=time(NULL)+1;
                } else {
                    release_job(x,job);
                    if(x->recovery_pending) recover_outcomes(x,x->routing_scope);
                }
            } else if(ok) job->confirmed=now;
        }
        free(w.body);
        if(!ok && !permanent) retry=time(NULL)+1;
    }
    pthread_mutex_unlock(&x->lock);
    link_close(&link);return NULL;
}

static bool set_credential(HhExchange *x, unsigned slot, const char *value)
{
    if (!value || !*value || strlen(value) > (slot == HH_CATALOG_DEF ? HH_CATALOG_SIZE - 1 : 64) ||
        strpbrk(value, "\r\n")) return false;
    x->credentials[slot] = strdup(value);
    return x->credentials[slot] != NULL;
}
void hh_close(MgenHints *hints)
{
    if(hh_legacy(hints)) {
        json_object_put(hints->legacy->guide);
        free(hints->legacy);
        *hints=(MgenHints){0};
        return;
    }
    HhExchange *x=hints->exchange;
    if(!x) return;
    pthread_mutex_lock(&x->lock);
    if(x->publisher_started && *x->lineage_path && gp_lineage_sync()) {
        const char *instance=gp_process_instance();
        json_object *terminal=instance?json_object_new_object():NULL;
        if(terminal) {
            add_string(terminal,"process",instance);
            GpLineageEvent event={.engine=hh_worker_name(x->source),.generation=x->generation,.context=x->context,
                .event="lineage_terminal",.observation=terminal};
            if(!gp_lineage_write(&event,0) || !gp_lineage_sync())
                fprintf(stderr,"HH could not seal the native lineage stream\n");
            json_object_put(terminal);
        }
    }
    struct timespec deadline;
    uint64_t lineage_end=0;
    if(x->lineage_path[0] && x->publisher_started && x->connected && x->lineage_negotiated &&
       lineage_file_end(x,&lineage_end) && x->lineage_cursor<lineage_end &&
       !clock_gettime(CLOCK_REALTIME,&deadline)) {
        deadline.tv_sec+=3;
        x->lineage_draining=true;
        pthread_cond_broadcast(&x->wake);
        while(x->connected && x->lineage_cursor<lineage_end &&
              !pthread_cond_timedwait(&x->wake,&x->lock,&deadline)) {}
    }
    atomic_store(&x->stopping,true);
    HhDevelopment *development=x->development;
    pthread_mutex_lock(&development_lock);
    if(development_owner==x) {
        atomic_store(&development_enabled,false);
        atomic_store_explicit(&development_paused,false,memory_order_relaxed);
        development_active=NULL;
        development_owner=NULL;
    }
    if(development) {
        development->stopping=true;
        pthread_cond_broadcast(&development->wake);
    }
    pthread_mutex_unlock(&development_lock);
    pthread_cond_broadcast(&x->wake);
    pthread_mutex_unlock(&x->lock);
    if(x->publisher_started)pthread_join(x->publisher,NULL);
    if(x->receiver_started)pthread_join(x->receiver,NULL);
    if(development) {
        pthread_join(development->writer,NULL);
        uint64_t lost=development->skipped_pressure+development->dropped_full+development->dropped_shutdown+
            development->rejected_local+development->write_failures;
        if(lost) fprintf(stderr,"HH development coverage incomplete: %" PRIu64 " unrecorded observations\n",lost);
        if(!lost || !access(development->loss_path,F_OK)) {
            if((unlink(development->active_path) && errno!=ENOENT) || fsync(development->dir))
                fprintf(stderr,"HH development spool could not seal the shutdown boundary\n");
        }
        close(development->dir);
        pthread_cond_destroy(&development->wake);
        free(development);
    }
    if(!checkpoint_trace(x,true)) fprintf(stderr,"HH opportunity journal could not flush %" PRIu64 " records\n",x->trace_sequence);
    json_object_put(x->trace_rows);
    json_object_put(x->last_clarification);
    discard_replay_pending(x);
    json_object_put(x->replay);json_object_put(x->replay_ids);json_object_put(x->replay_reverse);
    for(unsigned i=0;i<HH_FAMILIES;i++) free(x->slots[i].body);
    for(unsigned i=0;i<HH_JOBS;i++) {free(x->jobs[i].reservation);free(x->jobs[i].outcome);json_object_put(x->jobs[i].selected);json_object_put(x->jobs[i].donor_observation);}
    for(unsigned i=0;i<HH_WORKERS;i++) {
        json_object_put(hints->guides[i]); for(unsigned j=0;j<HH_LOCAL;j++) json_object_put(x->donors[i][j].envelope);
    }
    json_object_put(x->source_feedback);json_object_put(x->receiver_feedback);json_object_put(x->canary);
    pthread_cond_destroy(&x->wake);
    pthread_mutex_destroy(&x->lock);
    for (size_t i = 0; i < HH_AUTH_FIELDS; ++i) free(x->credentials[i]);
    OPENSSL_cleanse(x->auth_key, sizeof x->auth_key);
    free(x);
    *hints=(MgenHints){0};
}
bool hh_open(MgenHints *hints,const char *directory,const char *generation,const char *policy,
             const char *minutes_sha,const char *hourly_sha,const char *worker,const char *context,int signal_seconds,
             const volatile sig_atomic_t *worker_stopping)
{
    if(signal_seconds!=60 && signal_seconds!=3600) return false;
    const char *signal = signal_seconds==60 ? "M1" : "H1";
    if(!directory || !*directory || strlen(directory)>=PATH_MAX-185) return false;
    const int src = hh_mvgp_slot(mvgp_worker_config.worker_id);
    if(src<0 || !worker || strcmp(worker,"mvgp") || !uuid(generation) || !digest(context) ||
       !digest(policy) || !digest(minutes_sha) || !digest(hourly_sha)) return false;
    const char *mode="all", *selector="uniform", *cohort=context;
    const unsigned edges=hh_default_edges((unsigned)src);
    char edge_value[12];
    snprintf(edge_value,sizeof edge_value,"%u",edges);
    HhExchange *x=calloc(1,sizeof *x);if(!x) return false;
    if(pthread_mutex_init(&x->lock,NULL)) {free(x);return false;}
    if(pthread_cond_init(&x->wake,NULL)) {pthread_mutex_destroy(&x->lock);free(x);return false;}
    hints->exchange=x;strcpy(x->directory,directory);x->source=(unsigned)src;strcpy(x->selector,selector);
    x->worker_stopping=worker_stopping;
    char seed_input[64],seed_hex[65];
    snprintf(seed_input,sizeof seed_input,"hh-draw/2:%s:%s",generation,worker);hash_string(seed_input,seed_hex);seed_hex[16]=0;
    x->random=strtoull(seed_hex,NULL,16);if(!x->random)x->random=1;
    x->enabled=15;
    x->edge_mask=edges;
    atomic_init(&x->stopping,false);atomic_init(&x->reconnect,false);
    strcpy(x->mode,mode);strcpy(x->cohort,cohort);strcpy(x->context,context);strcpy(x->generation,generation);
    if(!make_attempt(x->counter_epoch)) goto fail;
    const char *label_profile=hh_label_profile();
    if(!label_profile) goto fail;
    int catalog_length=hh_catalog_text(x->catalog_definition,sizeof x->catalog_definition,src==0,signal,label_profile,3);
    if(catalog_length<1 || (size_t)catalog_length>=sizeof x->catalog_definition) goto fail;
    hash_string(x->catalog_definition,x->catalog);
    const char *binary=mgen_runtime_binary();
    if(!digest(binary)) goto fail;
    if (!hh_wire_auth_key(mvgp_worker_config.token, x->auth_key) ||
        !set_credential(x, HH_EDGES, edge_value) || !set_credential(x, HH_CATALOG, x->catalog) ||
        !set_credential(x, HH_CATALOG_DEF, x->catalog_definition) || !set_credential(x, HH_INBOX, x->counter_epoch) ||
        !set_credential(x, HH_BINARY, binary) || !set_credential(x, HH_LABELS, label_profile) ||
        !set_credential(x, HH_GEN, generation) || !set_credential(x, HH_POLICY, policy) ||
        !set_credential(x, HH_MINUTES, minutes_sha) || !set_credential(x, HH_HOURLY, hourly_sha) ||
        !set_credential(x, HH_CONTEXT, context) || !set_credential(x, HH_COHORT, cohort) ||
        !set_credential(x, HH_MODE, mode) || !set_credential(x, HH_SELECTOR, selector) ||
        !set_credential(x, HH_IR, "hh-ir/2")) goto fail;
    x->receiver_started=pthread_create(&x->receiver,NULL,receive_records,x)==0;
    if(!x->receiver_started) goto fail;
    x->publisher_started=pthread_create(&x->publisher,NULL,publish_records,x)==0;
    if(!x->publisher_started) goto fail;
    return true;
fail:
    hh_close(hints);return false;
}
bool hh_recording_operations(const MgenHints *hints)
{
    return hints && hints->exchange && hints->exchange->registered_study && gp_lineage_enabled();
}
void hh_local_measurement(const MgenHints *hints,const char *native_id,json_object *descriptor,
                          const HhAttempt *origin,int64_t margin,bool eligible)
{
    if(!hh_recording_operations(hints) || !digest(native_id) || !descriptor || margin==INT64_MIN) return;
    HhExchange *x=hints->exchange;
    GpLineageEvent op={.engine=hh_worker_name(x->source),.generation=x->generation,.context=x->context,
        .strategy=native_id,.event="hh_development",.hh_descriptor=descriptor,.hh_margin=margin,
        .hh_eligible=eligible,.hh_attempt_id=origin?origin->attempt_id:NULL};
    gp_lineage_write(&op,0);
}
void hh_refresh(MgenHints *hints)
{
    (void)hints;
}
unsigned hh_exposure(MgenHints *hints,unsigned candidates)
{
    HhExchange *x=hints->exchange;
    if(!x || (!x->enabled && !x->registered_study)) return 0;
#ifdef MVGP
    if(pthread_mutex_trylock(&x->lock)) return 0;
#else
    pthread_mutex_lock(&x->lock);
#endif
    if(x->replay_diverged || (x->replay && !replay_next(x))) {pthread_mutex_unlock(&x->lock);return 0;}
    x->exposure_remainder+=candidates;
    if(!replay_availability(x)) {pthread_mutex_unlock(&x->lock);return 0;}
    unsigned due=(unsigned)(x->exposure_remainder/HH_EXPOSURE_STRIDE);
    if(x->replay && due) {
        json_object *next=replay_next(x);
        unsigned expected=(unsigned)json_object_get_uint64(json_object_array_get_idx(next,1));
        if(strcmp(replay_part(next,0),"scheduled") || due<expected) {
            pthread_mutex_unlock(&x->lock);return 0;
        }
        due=expected;
    }
    x->exposure_remainder-=(uint64_t)due*HH_EXPOSURE_STRIDE;
    if(!trace_poll(x,"scheduled",due,NULL)) due=0;
    x->scheduled+=due;
    pthread_mutex_unlock(&x->lock);
    return x->enabled?due:0;
}
enum HhRepair hh_repair(const json_object *offer)
{
    if(strcmp(field(offer,"archive"),"frontier")) return HH_REPAIR_NONE;
    const json_object *dev=repair_observation(offer);
    if(!json_object_is_type(member(dev,"complete"),json_type_boolean) || !json_object_get_boolean(member(dev,"complete")))
        return HH_REPAIR_CLARIFY;
    const char *const axes[]={"profit_deficit_ppm","trade_deficit_ppm","drawdown_excess_ppm"};
    const enum HhRepair kind[]={HH_REPAIR_PROFIT,HH_REPAIR_ACTIVITY,HH_REPAIR_RISK};
    enum HhRepair best=HH_REPAIR_NONE;int64_t largest=0;
    for(unsigned i=0;i<3;i++) {
        json_object *value=member(dev,axes[i]);
        if(!json_object_is_type(value,json_type_int) || json_object_get_int64(value)<0) return HH_REPAIR_CLARIFY;
        int64_t deficit=json_object_get_int64(value);
        if(deficit>largest) {largest=deficit;best=kind[i];}
    }
    if(best==HH_REPAIR_PROFIT) {
        double share;
        if(repair_commission_share(dev,&share) && share>=1.) return HH_REPAIR_COST;
        RepairYears years;
        if(repair_years(dev,&years) && years.profitable && years.losing) return HH_REPAIR_STABILITY;
    }
    return best;
}
static double choice_weight(HhExchange *x,const json_object *offer,unsigned source,unsigned mode)
{
    if(!strcmp(x->selector,"uniform")) return 1.;
    json_object *strategy=member(offer,"strategy");
    char family[112],edge[16];
    snprintf(family,sizeof family,"%c:%s:%s:%s",!strcmp(field(offer,"archive"),"elite")?'E':'F',
        field(strategy,"direction"),field(member(strategy,"entry"),"kind"),field(member(strategy,"exit"),"kind"));
    snprintf(edge,sizeof edge,"%u:%u",source,mode);
    json_object *row=member(member(x->receiver_feedback,family),edge);
    feedback_read(x,row,"donor_selection");
    double count=json_object_get_double(member(row,"n_gain")),sum=json_object_get_double(member(row,"gain"));
    double mean=(sum+json_object_get_double(member(row,"ancestral_gain")))/
        (4.+count+json_object_get_double(member(row,"ancestral_weight")));
    if(mean>0) mean/=1.+log1p(selector_effort(row));
    double variance=count>1?fmax(0.,(json_object_get_double(member(row,"gain2"))-sum*sum/count)/(count-1.)):1.;
    double compared=(double)(x->pairs[1]+x->pairs[2]+x->pairs[3]+x->pairs[4]);
    double local_wins=compared ? x->pairs[3]/compared : 0.;
    double explore=(1.+local_wins)/sqrt(1.+compared/(1.+count));
    double reuse_value=0;
    if(mode==3 && x->development_contract.historical_count>0) {
        json_object *mask=member(member(offer,"development_outcome"),"reusable_learning_mask");
        unsigned expected=1+(unsigned)x->development_contract.historical_count*(hh_lstm_worker(x->source) && hh_lstm_worker((unsigned)source)?3:2);
        if(json_object_is_type(mask,json_type_array)) {
            double coverage=fmin(1.,(double)json_object_array_length(mask)/expected);
            reuse_value=coverage*(x->refinement?.125:.25)/(1.+selector_effort(row));
        }
    }
    double bound=fmin(1.,mean+reuse_value+explore*sqrt(variance/(count+1.)));
    return 0.25+0.75*(1.+bound)/2.;
}
void hh_search_phase(MgenHints *hints,bool refinement)
{
    HhExchange *x=hints->exchange;
    if(!x) return;
#ifdef MVGP
    if(pthread_mutex_trylock(&x->lock)) return;
#else
    pthread_mutex_lock(&x->lock);
#endif
    x->refinement=refinement;
    pthread_mutex_unlock(&x->lock);
}
void hh_slot_unavailable(MgenHints *hints)
{
    HhExchange *x=hints->exchange;
    if(!x || !x->enabled) return;
    pthread_mutex_lock(&x->lock);x->no_slot++;trace_poll(x,"no_slot",1,NULL);pthread_mutex_unlock(&x->lock);
}
void hh_idle_probe(MgenHints *hints)
{
    HhExchange *x=hints->exchange;
    if(!x || !x->enabled) return;
    pthread_mutex_lock(&x->lock);trace_poll(x,"idle_probe",1,NULL);pthread_mutex_unlock(&x->lock);
}
const json_object *hh_next(MgenHints *hints)
{
    if(hh_legacy(hints)) {
        HhLegacy *legacy=hints->legacy;
        json_object *response=legacy_request(legacy,"next",NULL,0);
        json_object *guide=member(response,"hint");
        int source=worker_index(field(guide,"source"));
        json_object_put(legacy->guide);
        legacy->guide=source>=0 && (unsigned)source!=legacy->source?json_object_get(guide):NULL;
        json_object_put(response);
        return legacy->guide;
    }
    return hh_next_compatible(hints,NULL,15);
}
static bool better_than_local(const HhExchange *x,const json_object *offer,
                              const HhGatedAdapter *gated,void *context,unsigned family)
{
    const bool elite = !strcmp(field(offer,"archive"),"elite");
    const int64_t margin = json_object_get_int64(member(offer,"margin_cents"));
    if(gated) return gated->better_than_family(context,family,elite,margin);
    if(!x->local_baseline_known) return true;
    return elite != x->local_baseline_eligible ? elite : margin > x->local_baseline_margin;
}

static const json_object *poll_compatible(MgenHints *hints,unsigned (*capabilities)(const json_object *offer),
                                          unsigned modes_allowed,const HhAttempt *retry,void *ctx,
                                          unsigned (*adapter)(void *,const json_object *),
                                          const HhGatedAdapter *gated,bool prepare)
{
    const bool live=hh_live_search(hints);
    HhExchange *x=hints?hints->exchange:NULL;
    if(!x) return NULL;
    if(live) modes_allowed&=HH_REUSE|HH_VARIATION;
    if(!modes_allowed || (prepare && !live)) return NULL;
#ifdef MVGP
    if(pthread_mutex_trylock(&x->lock)) return NULL;
#else
    pthread_mutex_lock(&x->lock);
#endif
    if(!replay_availability(x)) {pthread_mutex_unlock(&x->lock);return NULL;}
    if(x->replay_diverged || (x->replay && !replay_next(x))) {pthread_mutex_unlock(&x->lock);return NULL;}
    if(!prepare) x->polls++;
    if(retry && !trace_poll(x,"retry",1,retry->attempt_id)) {pthread_mutex_unlock(&x->lock);return NULL;}
    for(size_t i=0;i<HH_JOBS;i++) {
        Job *job=&x->jobs[i];
        if(!job->selected || job->claimed) continue;
        if(live) {
            const int selected_mode=index_of(job->attempt.mode,modes,4);
            if(selected_mode<0 || !(modes_allowed&(1u<<selected_mode))) continue;
            if(prepare) {pthread_mutex_unlock(&x->lock);return NULL;}
        }
        json_object *selection=NULL;
        bool ready=job->confirmed && time(NULL)<job->confirmed+HH_LEASE_SECONDS && !strcmp(x->routing_scope,field(job->selected,"scope"));
        if(x->replay && !strcmp(replay_part(replay_next(x),0),"pending")) ready=false;
        if(!trace_poll(x,ready?"ready":"pending",1,job->attempt.attempt_id)) {pthread_mutex_unlock(&x->lock);return NULL;}
        if(ready) {
            int src=worker_index(job->attempt.source);
            selection=json_object_get(job->selected);
            json_object_put(hints->guides[src]);hints->guides[src]=selection;
        }
        if(!selection) x->waiting_lease++;
        pthread_mutex_unlock(&x->lock);
        return selection;
    }
    if(!x->enabled) {pthread_mutex_unlock(&x->lock);return NULL;}
    if(!x->connected) {if(!prepare) x->offline_polls++;trace_poll(x,"offline",1,NULL);pthread_mutex_unlock(&x->lock);return NULL;}
    struct Choice {unsigned source,slot,mode;double weight;const char *role,*part;Clarification clarification;};
    struct Choice choices[HH_WORKERS*HH_LOCAL*5];
    size_t count=0;double total=0;time_t now=time(NULL);
    for(unsigned src=0;src<HH_WORKERS;src++) for(unsigned slot=0;slot<HH_LOCAL;slot++) {
        Donor *d=&x->donors[src][slot];
        bool available=d->envelope && (x->replay?d->trace_available:d->expires>now);
        if(x->registered_study && d->trace_available!=available) {
            if((available && !replay_offer(x,d->envelope,src)) ||
               !trace_poll(x,available?"input_offer_available":"input_offer_removed",1,field(d->envelope,"offer_id"))) {
                pthread_mutex_unlock(&x->lock);return NULL;
            }
            d->trace_available=available;
        }
        if(!available || (retry && !strcmp(field(d->envelope,"strategy_id"),retry->donor_id))) continue;
        if(live && (!json_object_get_boolean(member(member(d->envelope,"development"),"complete")) ||
           !json_object_is_type(member(d->envelope,"margin_cents"),json_type_int))) continue;
        if(gated && d->family && !gated->family_ready(ctx,d->family)) continue;
        const bool recheck_local_reuse=live && x->source==0 && adapter && !(d->capabilities&HH_REUSE) &&
            json_object_get_boolean(member(d->envelope,"reuse_exact_witness")) && now>d->capabilities_checked;
        if(!d->capabilities_known || recheck_local_reuse) {
            const unsigned previous=d->capabilities;
            const unsigned selected=gated?gated->capabilities(ctx,d->envelope,&d->family):
                adapter?adapter(ctx,d->envelope):capabilities?capabilities(d->envelope):HH_EXACT;
            if(gated && d->family && !gated->family_ready(ctx,d->family)) continue;
            d->capabilities_checked=now;
            d->capabilities=selected;
            if(!digest(field(d->envelope,"donor_catalog")) || strcmp(field(d->envelope,"receiver_catalog"),x->catalog))
                d->capabilities&=HH_EXACT;
            if(x->canary) {
                json_object *edge=member(x->canary,hh_worker_name(src));
                const char *binary=mgen_runtime_binary(),*labels=hh_label_profile();
                if(!edge || !binary || !labels || strcmp(field(edge,"source_binary"),field(d->envelope,"donor_binary")) ||
                   strcmp(field(edge,"target_binary"),binary) || strcmp(field(edge,"labels"),labels) ||
                   strcmp(field(edge,"source_catalog"),field(d->envelope,"donor_catalog")) ||
                   strcmp(field(edge,"target_catalog"),x->catalog)) d->capabilities=0;
                else d->capabilities&=json_object_get_int(member(edge,"modes")) | HH_ENTRY_PART | HH_EXIT_PART;
            }
            if(!d->capabilities_known && strchr(field(d->envelope,"component_role"),':') && !(d->capabilities&HH_COMPONENT))
                x->unsupported_subtrees++;
            d->capabilities_known=true;
            for(unsigned bit=0;bit<6;bit++) if((d->capabilities&~previous)&(1u<<bit)) x->capability_count[bit]++;
        }
        const enum HhRepair repair=hh_repair(d->envelope);
        const Clarification clarification=repair==HH_REPAIR_CLARIFY ?
            missing_observations(&x->development_contract,repair_observation(d->envelope)):(Clarification){0};
        const bool adaptive=!strcmp(x->selector,"adaptive");
        for(unsigned m=0;m<4;m++) {
            if(!(x->enabled&modes_allowed&d->capabilities&(1u<<m)) || d->uses[m]>=attempts_per_mode[m] ||
               (m==3 && (!json_object_get_boolean(member(d->envelope,"reuse_qualified")) ||
                          json_object_get_int64(member(d->envelope,"offered_at"))<=0)) ||
               (!strcmp(field(d->envelope,"delivery_class"),"component") && m!=2)) continue;
            if(live && m==3 && !json_object_get_boolean(member(d->envelope,"reuse_exact_witness"))) continue;
            if(live && m==1 && !better_than_local(x,d->envelope,gated,ctx,d->family)) continue;
            if(adaptive && repair==HH_REPAIR_CLARIFY && (m!=0 || !clarification_count(clarification))) continue;
            double weight=choice_weight(x,d->envelope,src,m);
            if(m==2 && member(d->envelope,"component_ids")) {
                const char *const roles[]={"entry","exit"};
                int parts=d->capabilities&(HH_ENTRY_PART|HH_EXIT_PART);
                if(parts==(HH_ENTRY_PART|HH_EXIT_PART)) weight*=0.5;
                for(unsigned int r=0;r<2;r++) {
                    if(!(parts&(HH_ENTRY_PART<<r))) continue;
                    const char *id=field(member(d->envelope,"component_ids"),roles[r]);
                    if(!digest(id)) continue;
                    double role_weight=weight;
                    if(!strcmp(x->selector,"adaptive") && ((repair==HH_REPAIR_RISK && r==0) ||
                       (repair==HH_REPAIR_ACTIVITY && r==1))) role_weight*=.25;
                    choices[count++]=(struct Choice){src,slot,m,role_weight,roles[r],id,{0}};total+=role_weight;
                }
            } else {
                choices[count++]=(struct Choice){src,slot,m,weight,field(d->envelope,"component_role"),
                    field(d->envelope,"component_sha256"),m==0?clarification:(Clarification){0}};
                total+=weight;
            }
        }
    }
    json_object *out=NULL;
    if(count) {
        if(x->replay) {
            json_object *draw=replay_next(x);
            json_object *requested=json_object_array_get_idx(member(x->replay,"events"),x->replay_cursor+1);
            if(!strcmp(replay_part(draw,0),"input_draw") && !strcmp(replay_part(requested,0),"lease_requested")) {
                json_object *lease=member(member(x->replay,"leases"),replay_part(requested,3));
                json_object *options=member(lease,"options");
                if(!json_object_is_type(options,json_type_array) || json_object_array_length(options)!=count ||
                   (*field(lease,"search_phase") && strcmp(field(lease,"search_phase"),x->refinement?"refinement":"discovery"))) {
                    replay_stop(x,"eligible_options_or_phase");pthread_mutex_unlock(&x->lock);return NULL;
                }
                total=0;
                for(size_t at=0;at<count;at++) {
                    json_object *option=json_object_array_get_idx(options,at);
                    const char *reference=replay_part(option,0),*component=replay_part(option,1);
                    const int mode=json_object_get_int(json_object_array_get_idx(option,2));
                    const double weight=json_object_get_double(json_object_array_get_idx(option,3));
                    size_t found=at;
                    for(;found<count;found++) {
                        const struct Choice *choice=&choices[found];
                        const char *offer=field(x->donors[choice->source][choice->slot].envelope,"offer_id");
                        const char *part=choice->part && digest(choice->part)?choice->part:"";
                        if((int)choice->mode==mode && !strcmp(component,part) && replay_identity(x,reference,offer,false)) break;
                    }
                    if(found==count || !isfinite(weight) || weight<=0 || weight>1) {
                        replay_stop(x,"eligible_option_identity");pthread_mutex_unlock(&x->lock);return NULL;
                    }
                    struct Choice choice=choices[found];
                    choices[found]=choices[at];
                    choice.weight=weight;
                    choices[at]=choice;
                    total+=weight;
                }
            }
        }
        x->random^=x->random>>12; x->random^=x->random<<25; x->random^=x->random>>27;
        uint64_t rng=x->random*UINT64_C(2685821657736338717);
        if(!trace_bits(x,"input_draw",NULL,rng)) {pthread_mutex_unlock(&x->lock);return NULL;}
        double draw=(double)(rng>>11)*0x1.0p-53*total;
        size_t i=0;while(i+1<count && draw>=choices[i].weight) {draw-=choices[i].weight;++i;}
        if(live) {
            i=0;
            for(size_t j=1;j<count;j++) {
                const struct Choice *a=&choices[j],*b=&choices[i];
                if(a->mode!=b->mode) {
                    if(a->mode==3) i=j;
                    continue;
                }
                const json_object *candidate=x->donors[a->source][a->slot].envelope;
                const json_object *best=x->donors[b->source][b->slot].envelope;
                const bool elite=!strcmp(field(candidate,"archive"),"elite"),best_elite=!strcmp(field(best,"archive"),"elite");
                const int64_t margin=json_object_get_int64(member(candidate,"margin_cents"));
                const int64_t best_margin=json_object_get_int64(member(best,"margin_cents"));
                if((elite && !best_elite) || (elite==best_elite && margin>best_margin)) i=j;
            }
        }
        struct Choice c=choices[i];
        json_object *donor=x->donors[c.source][c.slot].envelope;
        if(x->replay) {
            json_object *next=replay_next(x);
            const char *reason=replay_part(next,0);
            if((strcmp(reason,"lease_requested") && strcmp(reason,"capacity")) ||
               !replay_identity(x,replay_part(next,2),field(donor,"offer_id"),false)) {
                replay_stop(x,"selected_offer");pthread_mutex_unlock(&x->lock);return NULL;
            }
            if(!strcmp(reason,"capacity")) {
                trace_poll(x,"capacity",1,field(donor,"offer_id"));
                x->lease_capacity_blocks++;
                pthread_mutex_unlock(&x->lock);return NULL;
            }
            json_object *lease=member(member(x->replay,"leases"),replay_part(next,3));
            if(!lease || i!=json_object_get_uint64(member(lease,"selected")) || strcmp(field(lease,"mode"),modes[c.mode]) ||
               strcmp(field(lease,"component"),c.part && digest(c.part)?c.part:"")) {
                replay_stop(x,"lease_mode_or_component");pthread_mutex_unlock(&x->lock);return NULL;
            }
        }
        if(json_object_deep_copy(donor,&out,NULL)==0 && out) {
            add_string(out,"selector_mode",modes[c.mode]);
            if(c.mode==2 && c.part && digest(c.part)) {
                add_string(out,"component_role",c.role);add_string(out,"component_sha256",c.part);
            }
            json_object_object_add(out,"propensity",json_object_new_double(live?1.:c.weight/total));
            json_object_object_add(out,"opportunities",json_object_new_int((int)count));
            if(x->registered_study) {
                json_object *decision=json_object_new_object(),*options=json_object_new_array_ext((int)count);
                bool ok=decision && options;
                if(ok) {
                    char sampled[17];snprintf(sampled,sizeof sampled,"%016" PRIx64,rng);
                    add_string(decision,"policy","family-ucb/2");add_string(decision,"rng",sampled);
                    add_string(decision,"search_phase",x->refinement?"refinement":"discovery");
                    json_object_object_add(decision,"selected",json_object_new_int((int)i));
                    json_object_object_add(decision,"options",options);
                    for(size_t k=0;k<count;k++) {
                        struct Choice opt=choices[k];
                        json_object *env=x->donors[opt.source][opt.slot].envelope,*tuple=json_object_new_array_ext(4);
                        if(!tuple) {ok=false;break;}
                        json_object_array_add(tuple,json_object_get(member(env,"offer_id")));
                        json_object_array_add(tuple,opt.part && digest(opt.part)?json_object_new_string(opt.part):NULL);
                        json_object_array_add(tuple,json_object_new_int((int)opt.mode));
                        json_object_array_add(tuple,json_object_new_double(opt.weight));
                        json_object_array_add(options,tuple);
                    }
                    if(ok) json_object_object_add(out,"decision",decision);
                    else json_object_put(decision);
                } else {json_object_put(decision);json_object_put(options);}
                if(!ok) {json_object_put(out);pthread_mutex_unlock(&x->lock);return NULL;}
            }
            char attempt[37];
            const enum LeaseRequest requested=request_lease(x,&x->donors[c.source][c.slot],out,c.source,c.mode,rng,
                retry!=NULL,c.clarification,attempt);
            if(requested!=LEASE_REQUESTED) {
                if(requested==LEASE_QUEUE_FULL) x->lease_capacity_blocks++;
                else x->lease_request_errors++;
                trace_poll(x,"capacity",1,field(out,"offer_id"));
            } else {
                x->lease_requested++;
                trace_schedule(x,"lease_requested",1,field(out,"offer_id"),attempt);
            }
            json_object_put(out);out=NULL;
        }
    } else if(!prepare) {x->no_donors++;trace_poll(x,"no_compatible_donor",1,NULL);}
    pthread_mutex_unlock(&x->lock);return out;
}
const json_object *hh_next_for_adapter(MgenHints *hints,void *context,unsigned (*capabilities)(void *,const json_object *))
{
    return poll_compatible(hints,NULL,15,NULL,context,capabilities,NULL,false);
}
const json_object *hh_next_for_gated_adapter(MgenHints *hints,void *context,const HhGatedAdapter *adapter)
{
    return poll_compatible(hints,NULL,15,NULL,context,NULL,adapter,false);
}
const json_object *hh_next_compatible(MgenHints *hints,unsigned (*capabilities)(const json_object *offer),unsigned modes_allowed)
{
    return poll_compatible(hints,capabilities,modes_allowed,NULL,NULL,NULL,NULL,false);
}
void hh_prepare(MgenHints *hints,unsigned (*capabilities)(const json_object *offer),unsigned modes_allowed)
{
    poll_compatible(hints,capabilities,modes_allowed,NULL,NULL,NULL,NULL,true);
}
void hh_prepare_for_adapter(MgenHints *hints,void *context,unsigned (*capabilities)(void *,const json_object *))
{
    poll_compatible(hints,NULL,15,NULL,context,capabilities,NULL,true);
}
void hh_prepare_for_gated_adapter(MgenHints *hints,void *context,const HhGatedAdapter *adapter)
{
    poll_compatible(hints,NULL,15,NULL,context,NULL,adapter,true);
}
void hh_search_baseline(MgenHints *hints,bool eligible,int64_t margin)
{
    if(!hh_live_search(hints) || margin==INT64_MIN) return;
    HhExchange *x=hints->exchange;
    pthread_mutex_lock(&x->lock);
    if(!x->local_baseline_known || (eligible && !x->local_baseline_eligible) ||
       (eligible==x->local_baseline_eligible && margin>x->local_baseline_margin)) {
        x->local_baseline_known=true;
        x->local_baseline_eligible=eligible;
        x->local_baseline_margin=margin;
    }
    pthread_mutex_unlock(&x->lock);
}
void hh_search_gain(MgenHints *hints,bool evaluation_saved,bool local_record_improved)
{
    HhExchange *x=hints?hints->exchange:NULL;
    if(!x || (!evaluation_saved && !local_record_improved)) return;
    pthread_mutex_lock(&x->lock);
    x->evaluations_saved+=evaluation_saved;
    x->guided_local_records+=local_record_improved;
    pthread_mutex_unlock(&x->lock);
}
void hh_retry(MgenHints *hints,const HhAttempt *attempt,const char *reason,unsigned (*capabilities)(const json_object *offer),unsigned modes_allowed)
{
    if(!attempt->retry && (!strcmp(reason,"incompatible") || !strcmp(reason,"incompatible_subtree") ||
       !strcmp(reason,"incompatible_label") || !strcmp(reason,"duplicate") || !strcmp(reason,"no_variation")))
        poll_compatible(hints,capabilities,modes_allowed,attempt,NULL,NULL,NULL,false);
}
static json_object *legacy_stats(MgenHints *hints)
{
    json_object *response=legacy_request(hints->legacy,"status",NULL,0);
    json_object *status=member(response,"status");
    json_object *s=json_object_is_type(status,json_type_object)?json_object_get(status):NULL;
    json_object_put(response);
    if(!s) {
        s=json_object_new_object();
        if(!s) return NULL;
        json_object_object_add(s,"connected",json_object_new_boolean(false));
    }
    add_string(s,"mode","legacy-v1");
    add_string(s,"run_id",hints->legacy->generation);
    add_string(s,"cohort",hints->legacy->cohort);
    json_object_object_add(s,"protocol_version",json_object_new_int(1));
    json_object_object_add(s,"transport_healthy",json_object_new_boolean(hh_legacy_healthy(hints)));
    return s;
}

static json_object *current_stats(MgenHints *hints)
{
    HhExchange *x=hints->exchange;
    json_object *s=json_object_new_object(); if(!s) return NULL;
    if(x) pthread_mutex_lock(&x->lock);
    const bool cooperating=x && x->enabled && x->connected;
    json_object_object_add(s,"connected",json_object_new_boolean(cooperating));
    json_object_object_add(s,"ready_peers",json_object_new_int(cooperating?__builtin_popcount(x->credits):0));
    json_object_object_add(s,"sent",json_object_new_uint64(x?x->sent:0));
    json_object_object_add(s,"received",json_object_new_uint64(x?x->received:0));
    json_object_object_add(s,"coalesced",json_object_new_uint64(x?x->coalesced:0));
    json_object_object_add(s,"oversize",json_object_new_uint64(x?x->oversize:0));
    json_object_object_add(s,"unconfirmed",json_object_new_uint64(x?x->unconfirmed:0));
    if(x) {
        add_string(s,"run_id",x->generation);
        if(x->canary_sha[0]) add_string(s,"canary_sha256",x->canary_sha);
        if(x->registered_study) json_object_object_add(s,"transport_connected",json_object_new_boolean(x->connected));
        if(cooperating && *x->relay_binary) add_string(s,"relay_binary_sha256",x->relay_binary);
        add_string(s,"counter_epoch",x->counter_epoch);
        if(x->replay) {
            json_object *replay=json_object_new_object();
            if(replay) {
                add_string(replay,"sha256",x->replay_sha);
                add_string(replay,"reference_sha256",field(x->replay,"reference_sha256"));
                add_string(replay,"state",x->replay_diverged?"diverged":replay_next(x)?"pending":"matched");
                json_object_object_add(replay,"checked",json_object_new_uint64(x->replay_cursor));
                json_object_object_add(replay,"expected",json_object_new_uint64(json_object_array_length(member(x->replay,"events"))));
                unsigned buffered=0;
                for(unsigned source=0;source<HH_WORKERS;source++) for(unsigned i=0;i<HH_LOCAL;i++)
                    buffered+=x->replay_pending_offers[source][i]!=NULL;
                json_object_object_add(replay,"buffered_offers",json_object_new_int((int)buffered));
                json_object_object_add(s,"schedule_replay",replay);
            }
        }
        if(hh_label_profile()) add_string(s,"label_profile",hh_label_profile());
        add_string(s,"label_manifest",label_manifest);
        if(*x->catalog) {
            add_string(s,"adapter_catalog",x->catalog);add_string(s,"adapter_definition",x->catalog_definition);
            json_object_object_add(s,"catalog_negotiated",json_object_new_boolean(x->catalog_negotiated));
        }
        json_object_object_add(s,"cooldown_blocks",json_object_new_uint64(x->cooldown_count));
        json_object_object_add(s,"unsupported_subtree_grammar",json_object_new_uint64(x->unsupported_subtrees));
        json_object_object_add(s,"local_operations_enabled",json_object_new_boolean(x->lineage_path[0]!=0));
        json_object_object_add(s,"full_lineage_negotiated",json_object_new_boolean(x->lineage_negotiated));
        json_object_object_add(s,"local_operations_error",json_object_new_boolean(x->lineage_error));
        json_object_object_add(s,"local_operations_bytes",json_object_new_uint64(x->lineage_bytes));
        json_object_object_add(s,"local_operations_rows",json_object_new_uint64(x->lineage_rows));
        json_object_object_add(s,"local_operations_offset",json_object_new_uint64(x->lineage_cursor));
        json_object_object_add(s,"lstm_telemetry_negotiated",json_object_new_boolean(x->lstm_telemetry_negotiated));
        json_object_object_add(s,"lstm_telemetry_acknowledged",json_object_new_uint64(x->lineage_windows));
        HhDevelopment *d=x->development;
        if(x->development_requested && !d) {
            json_object *coverage=json_object_new_object();
            if(coverage) {
                json_object_object_add(coverage,"admission_paused",json_object_new_boolean(false));
                json_object_object_add(coverage,"reporting_limited",json_object_new_boolean(true));
                json_object_object_add(coverage,"spool_unavailable",json_object_new_boolean(true));
                json_object_object_add(s,"development_outcomes",coverage);
            }
        } else if(d) {
            json_object *coverage=json_object_new_object();
            if(coverage) {
                pthread_mutex_lock(&development_lock);
                json_object_object_add(coverage,"accepted",json_object_new_uint64(d->accepted));
                json_object_object_add(coverage,"pending_ram",json_object_new_uint64(d->count+d->writing));
                json_object_object_add(coverage,"pending_spool",json_object_new_uint64(atomic_load(&d->pending_rows)));
                json_object_object_add(coverage,"spool_files",json_object_new_uint64(atomic_load(&d->files)));
                json_object_object_add(coverage,"acknowledged",json_object_new_uint64(atomic_load(&d->posted_rows)));
                json_object_object_add(coverage,"dropped_queue_full",json_object_new_uint64(d->dropped_full));
                json_object_object_add(coverage,"skipped_pressure",json_object_new_uint64(d->skipped_pressure));
                json_object_object_add(coverage,"dropped_shutdown",json_object_new_uint64(d->dropped_shutdown));
                json_object_object_add(coverage,"rejected_local",json_object_new_uint64(d->rejected_local));
                json_object_object_add(coverage,"write_failures",json_object_new_uint64(d->write_failures));
                json_object_object_add(coverage,"write_retries",json_object_new_uint64(d->write_retries));
                json_object_object_add(coverage,"admission_pauses",json_object_new_uint64(d->pauses));
                json_object_object_add(coverage,"admission_paused",json_object_new_boolean(false));
                json_object_object_add(coverage,"reporting_limited",json_object_new_boolean(!hh_development_ready()));
                json_object_object_add(coverage,"quarantined",json_object_new_uint64(atomic_load(&d->rejected_remote)));
                json_object_object_add(coverage,"spool_errors",json_object_new_uint64(atomic_load(&d->spool_errors)));
                json_object_object_add(coverage,"prior_incomplete",json_object_new_boolean(d->prior_incomplete));
                pthread_mutex_unlock(&development_lock);
                json_object_object_add(s,"development_outcomes",coverage);
            }
        }
        json_object_object_add(s,"scheduled",json_object_new_uint64(x->scheduled));
        json_object_object_add(s,"unrecorded_study_events",json_object_new_uint64(x->trace_lost));
        json_object_object_add(s,"candidates_per_opportunity",json_object_new_int(HH_EXPOSURE_STRIDE));
        json_object_object_add(s,"quarantined",json_object_new_uint64(x->quarantined));
        json_object_object_add(s,"polls",json_object_new_uint64(x->polls));
        json_object_object_add(s,"offline_polls",json_object_new_uint64(x->offline_polls));
        json_object_object_add(s,"empty_polls",json_object_new_uint64(x->no_donors));
        json_object_object_add(s,"pending_lease_polls",json_object_new_uint64(x->waiting_lease));
        json_object_object_add(s,"no_slot",json_object_new_uint64(x->no_slot));
        json_object_object_add(s,"lease_capacity_blocks",json_object_new_uint64(x->lease_capacity_blocks));
        json_object_object_add(s,"lease_request_errors",json_object_new_uint64(x->lease_request_errors));
        json_object_object_add(s,"lease_requested",json_object_new_uint64(x->lease_requested));
        json_object_object_add(s,"evaluations_saved",json_object_new_uint64(x->evaluations_saved));
        json_object_object_add(s,"guided_local_records",json_object_new_uint64(x->guided_local_records));
        json_object_object_add(s,"reservation_unavailable",json_object_new_uint64(x->no_slot+x->lease_capacity_blocks+x->lease_request_errors));
        json_object_object_add(s,"feedback_families",json_object_new_int(x->source_feedback?json_object_object_length(x->source_feedback):0));
        if(*x->family_work) add_string(s,"family_work_budget",x->family_work);
        add_string(s,"offer_profile_policy","annual-net-shares/1");
        json_object_object_add(s,"complementary_offers",json_object_new_uint64(x->complementary_offers));
        json_object_object_add(s,"queued_profiles_replaced",json_object_new_uint64(x->queued_profiles_replaced));
        json_object *clarification=json_object_new_object();
        if(clarification) {
            json_object_object_add(clarification,"started",json_object_new_uint64(x->clarification_started));
            json_object_object_add(clarification,"finished",json_object_new_uint64(x->clarification_finished));
            json_object_object_add(clarification,"observations_gained",json_object_new_uint64(x->clarification_observed));
            json_object_object_add(clarification,"elapsed_cost_ns",json_object_new_uint64(x->clarification_cost_ns));
            json_object_object_add(clarification,"last",json_object_get(x->last_clarification));
            json_object_object_add(s,"clarification",clarification);
        }
        json_object_object_add(s,"edge_mask",json_object_new_int((int)x->edge_mask));
        add_string(s,"mode",x->mode);add_string(s,"selector",x->selector);add_string(s,"cohort",x->cohort);
        json_object_object_add(s,"protocol_version",json_object_new_int(2));
        if(x->ir_negotiated) add_string(s,"ir","hh-ir/2");
        const char *const operations[]={"executable_replay","variation","component","label_profile","entry","exit"};
        json_object *supported=json_object_new_object();
        for(unsigned i=0;i<6;i++) json_object_object_add(supported,operations[i],json_object_new_uint64(x->capability_count[i]));
        json_object_object_add(s,"compatible_offers_by_operation",supported);
        static const char *const names[]={"started","both","guided_only","local_only","neither"};
        json_object *pairs=json_object_new_object();
        for(unsigned i=0;i<5;i++) json_object_object_add(pairs,names[i],json_object_new_uint64(x->pairs[i]));
        json_object_object_add(s,"pairs",pairs);
        pthread_mutex_unlock(&x->lock);
    }
    return s;
}

json_object *hh_stats(MgenHints *hints,uint64_t guided_evaluated,uint64_t guided_eligible,uint64_t local_evaluated,uint64_t local_eligible)
{
    json_object *s=hh_legacy(hints)?legacy_stats(hints):current_stats(hints);
    if(!s) return NULL;
    json_object_object_add(s,"guided_evaluated",json_object_new_uint64(guided_evaluated));
    json_object_object_add(s,"guided_eligible",json_object_new_uint64(guided_eligible));
    json_object_object_add(s,"local_evaluated",json_object_new_uint64(local_evaluated));
    json_object_object_add(s,"local_eligible",json_object_new_uint64(local_eligible));
    return s;
}
