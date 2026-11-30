#include "mgen-hints-core.h"
#include "mgen-hints-wire.h"

#include <event2/event.h>
#include <json-c/json.h>
#include <openssl/crypto.h>
#include <openssl/sha.h>
#include <openssl/rand.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

enum { WORKERS = HH_WORKERS };
static const int64_t max_sequence = INT64_C(9007199254740991);

typedef struct Stream {
    HhCore *core;
    HhTransport transport;
    struct event *expiry;
    int worker;
} Stream;

typedef struct {
    Stream *stream;
    char session[37], scope[65];
    int64_t sequence[WORKERS], pending[WORKERS], feedback[2];
    char pending_id[WORKERS][65],pending_delivery[WORKERS][65];
    int announced, known_workers;
} Worker;

struct HhCore {
    sqlite3 *db, *live_db;
    HhPeer peers[WORKERS];
    char relay_binary[65];
    time_t last_prune;
    struct event_base *base;
    struct event *refresh, *heartbeat;
    Worker workers[WORKERS];
    bool closing;
};

static void deliver(HhCore *core);


static bool digest(const char *s)
{
    return s && strlen(s) == 64 && strspn(s, "0123456789abcdef") == 64;
}

static bool valid_inbox(const char *s)
{
    if(!s || strlen(s)!=36) return false;
    for(unsigned i=0;i<36;i++) {
        if(i==8 || i==13 || i==18 || i==23) {if(s[i]!='-') return false;}
        else if(!strchr("0123456789abcdef",s[i])) return false;
    }
    return true;
}

static bool new_session(char out[37])
{
    unsigned char bytes[16];
    if (RAND_bytes(bytes, sizeof bytes) != 1) return false;
    bytes[6] = (bytes[6] & 15) | 64;
    bytes[8] = (bytes[8] & 63) | 128;
    const char *hex = "0123456789abcdef";
    size_t n = 0;
    for (size_t i = 0; i < sizeof bytes; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-';
        out[n++] = hex[bytes[i] >> 4];
        out[n++] = hex[bytes[i] & 15];
    }
    out[n] = 0;
    return true;
}

static void changed(HhCore *core)
{
    if (!core->closing && !evtimer_pending(core->refresh,NULL)) {
        const struct timeval interval={0,200000};
        evtimer_add(core->refresh,&interval);
    }
}

static bool writable(const Stream *s)
{
    return s && s->transport.writable(s->transport.context);
}

static unsigned credits(const HhCore *core, int sender)
{
    const Worker *source = &core->workers[sender];
    unsigned mask = 0;
    if (!source->stream) return 0;
    for (int i = 0; i < WORKERS; i++) {
        const Worker *peer = &core->workers[i];
        if ((core->peers[i].edge_mask & (hh_edge((unsigned)sender,(unsigned)i))) && (core->peers[sender].edge_mask & (hh_edge((unsigned)sender,(unsigned)i))) &&
            strcmp(core->peers[i].mode,"off") && i != sender && i < source->known_workers && sender < peer->known_workers && writable(peer->stream) && !peer->pending[sender] && !strcmp(peer->scope, source->scope))
            mask |= 1u << i;
    }
    return mask;
}

static bool write_frame(Stream *s, const char *frame)
{
    return writable(s) && s->transport.send(s->transport.context, frame);
}

static void drop_stream(Stream *s)
{
    HhCore *core = s->core;
    core->workers[s->worker] = (Worker){0};
    if (s->expiry) event_free(s->expiry);
    changed(core);
    s->transport.close(s->transport.context);
    free(s);
}

void hh_core_disconnect(void *stream)
{
    if (stream) drop_stream(stream);
}

void hh_core_drained(void *stream)
{
    if (stream) changed(((Stream *)stream)->core);
}

static void expire(evutil_socket_t fd, short events, void *arg)
{
    (void)fd; (void)events;
    drop_stream(arg);
}

static void refresh(evutil_socket_t fd, short events, void *arg)
{
    (void)fd; (void)events;
    HhCore *core = arg;
    deliver(core);
    for (int i = 0; i < WORKERS; ++i) {
        Worker *worker = &core->workers[i];
        const unsigned mask = credits(core, i);
        if (worker->stream && worker->announced != (int)mask) {
            char control[24];
            snprintf(control, sizeof control, ":credits %u\n\n", mask);
            if (write_frame(worker->stream, control)) worker->announced = (int)mask;
        }
    }
}

static void heartbeat(evutil_socket_t fd, short events, void *arg)
{
    (void)fd; (void)events;
    HhCore *core = arg;
    time_t now=time(NULL);
    if(now-core->last_prune>=60) {
        hh_archive_prune(core->db);
        hh_archive_prune_live(core->live_db);
        core->last_prune=now;
    }
    for (int i = 0; i < WORKERS; i++) if (core->workers[i].stream) write_frame(core->workers[i].stream, ":ping\n\n");
    changed(core);
}

HhCore *hh_core_new(struct event_base *base,bool operational,const char *relay_binary)
{
    if (!digest(relay_binary)) return NULL;
    HhCore *core = calloc(1, sizeof *core);
    if (!core) return NULL;
    strcpy(core->relay_binary, relay_binary);
    core->db=hh_archive_open(operational);
    if(!core->db) {free(core);return NULL;}
    if(operational && !(core->live_db=hh_archive_open_live(false))) {
        sqlite3_close(core->db);
        free(core);
        return NULL;
    }
    core->base = base;
    core->refresh = event_new(base, -1, 0, refresh, core);
    core->heartbeat = event_new(base, -1, EV_PERSIST, heartbeat, core);
    const struct timeval interval = {20, 0};
    if (core->refresh && core->heartbeat && event_add(core->heartbeat, &interval) == 0) return core;
    hh_core_free(core);
    return NULL;
}

void hh_core_free(HhCore *core)
{
    if (!core) return;
    core->closing = true;
    for (int i = 0; i < WORKERS; i++) if (core->workers[i].stream) drop_stream(core->workers[i].stream);
    if (core->heartbeat) event_free(core->heartbeat);
    if (core->refresh) event_free(core->refresh);
    sqlite3_close(core->db);
    sqlite3_close(core->live_db);
    free(core);
}

bool hh_core_session(const HhCore *core, unsigned worker, const char *session)
{
    return core && worker < WORKERS && core->workers[worker].stream && session &&
        !strcmp(core->workers[worker].session, session);
}

int hh_core_subscribe(HhCore *core, HhTransport transport, unsigned engine, const char *scope,
                      const char *const fields[], json_object *authorization, void **stream, char welcome[448])
{
    json_object *years=json_object_object_get(authorization,"development_years");
    json_object *from=json_object_object_get(authorization,"development_from_ts"),*until=json_object_object_get(authorization,"development_until_ts");
    if (engine >= WORKERS || !digest(scope)) return 403;
    const int index = (int)engine;
    if (core->workers[index].stream) return 429;
    const char *context=fields[HH_CONTEXT], *generation=fields[HH_GEN], *cohort=fields[HH_COHORT], *mode=fields[HH_MODE];
    const char *selector=fields[HH_SELECTOR], *inbox=fields[HH_INBOX], *ir=fields[HH_IR];
    if(ir && strcmp(ir,"hh-ir/2")) {return 422;}
    const char *binary=fields[HH_BINARY], *labels=fields[HH_LABELS];
    if((binary && !digest(binary)) || (labels && !digest(labels)) || (inbox && !valid_inbox(inbox)) || !selector || (strcmp(selector,"uniform") && strcmp(selector,"adaptive")) || !digest(context) || !digest(cohort) || !generation || strlen(generation)!=36 || !mode || strlen(mode)>=16 ||
       !json_object_is_type(from,json_type_int) || !json_object_is_type(until,json_type_int) || json_object_get_int64(from)>=json_object_get_int64(until) ||
       !json_object_is_type(years,json_type_array) || !json_object_array_length(years) || json_object_array_length(years)>HH_MAX_YEARS) {
        return 403;
    }
    HhPeer auth={.index=index,.count=(int)json_object_array_length(years),.from=json_object_get_int64(from),.until=json_object_get_int64(until)};
    const char *edges=fields[HH_EDGES];
    auth.edge_mask = hh_default_edges(engine);
    if (edges && !hh_parse_edges(edges, engine, &auth.edge_mask)) return 422;
    json_object *configured=json_object_object_get(authorization,"edge_mask");
    if(configured && (!json_object_is_type(configured,json_type_int) || json_object_get_int64(configured)!=auth.edge_mask)) {
        return 422;
    }
    const char *catalog=fields[HH_CATALOG],*definition=fields[HH_CATALOG_DEF];
    if(catalog || definition) {
        const char *signal=json_object_get_string(json_object_object_get(authorization,"signal_timeframe"));
        int version=definition && !strncmp(definition,"hh-catalog/1;",13)?1:
                    definition && !strncmp(definition,"hh-catalog/2;",13)?2:3;
        char expected[HH_CATALOG_SIZE];
        if(!catalog || !digest(catalog) || !definition || !labels || !digest(labels) || !signal ||
           (strcmp(signal,"M1") && strcmp(signal,"H1"))) {return 422;}
        int length=hh_catalog_text(expected,sizeof expected,index==0,signal,labels,version);
        if(length<1 || (size_t)length>=sizeof expected || strcmp(definition,expected)) {return 422;}
        unsigned char bytes[SHA256_DIGEST_LENGTH];char proof[65];
        SHA256((const unsigned char *)definition,strlen(definition),bytes);
        for(unsigned i=0;i<sizeof bytes;i++) snprintf(proof+2*i,3,"%02x",bytes[i]);
        if(strcmp(proof,catalog)) {return 422;}
        strcpy(auth.catalog,catalog);strcpy(auth.catalog_definition,definition);
    }
    auth.negotiated=ir!=NULL;
    const char *work=fields[HH_FAMILY_WORK];
    if(work) {
        char tail,canonical[48];long cap,initial,total=0,independent=0;
        const int cost_version=!strncmp(work,"v3:",3)?3:!strncmp(work,"v2:",3)?2:0;
        const bool partitioned=cost_version!=0;
        if(strlen(work)>=(partitioned?sizeof canonical:32) ||
           (partitioned ? sscanf(work+3,"%ld:%ld:%ld:%ld%c",&cap,&initial,&total,&independent,&tail)!=4 :
                          sscanf(work,"%ld:%ld%c",&cap,&initial,&tail)!=2) ||
           cap<1 || cap>INT32_MAX || initial<1 || initial>cap ||
           (partitioned && (!strcmp(cohort,context) || total<1 || total>INT32_MAX || independent<1 || independent>total-initial))) {
            return 403;
        }
        if(partitioned) {
            snprintf(canonical,sizeof canonical,"v%d:%ld:%ld:%ld:%ld",cost_version,cap,initial,total,independent);
            if(strcmp(work,canonical)) {return 403;}
        }
        auth.family_limit_ns=(int64_t)cap*INT64_C(1000000000);
        auth.initial_cost_ns=(int64_t)initial*INT64_C(1000000000);
        auth.receiver_total_ns=(int64_t)total*INT64_C(1000000000);
        auth.independent_floor_ns=(int64_t)independent*INT64_C(1000000000);
        auth.cost_version=cost_version;
    }
    if(inbox) strcpy(auth.inbox,inbox);
    if(binary) strcpy(auth.binary,binary);
    if(labels) strcpy(auth.labels,labels);
    strcpy(auth.scope,scope);strcpy(auth.context,context);strcpy(auth.generation,generation);strcpy(auth.mode,mode);strcpy(auth.selector,selector);strcpy(auth.cohort,cohort);
    for(int i=0;i<auth.count;i++) {
        json_object *v=json_object_array_get_idx(years,(size_t)i);
        auth.years[i]=json_object_get_int(v);
        if(!json_object_is_type(v,json_type_int) || auth.years[i]<1970 || auth.years[i]>9999 || (i && auth.years[i]<=auth.years[i-1])) {
            return 403;
        }
    }
    const int policy = hh_archive_work_policy(core->db, &auth);
    if (policy != 204) return policy;
    Worker worker = {.announced = -1, .known_workers = WORKERS};
    if (!new_session(worker.session)) return 503;
    memcpy(worker.scope, scope, sizeof worker.scope);
    Stream *native = calloc(1, sizeof *native);
    if (!native) return 503;
    *native = (Stream){.core = core, .transport = transport, .worker = index};
    const struct timeval lifetime = {3600, 0};
    native->expiry = evtimer_new(core->base, expire, native);
    if (!native->expiry || evtimer_add(native->expiry, &lifetime) < 0) {
        if (native->expiry) event_free(native->expiry);
        free(native);
        return 503;
    }
    worker.stream = native;
    if (*core->peers[index].generation && strcmp(core->peers[index].generation, auth.generation)) {
        for (int i = 0; i < WORKERS; ++i) {
            if (i != index && core->workers[i].stream && !strcmp(core->peers[i].scope, core->peers[index].scope))
                drop_stream(core->workers[i].stream);
        }
    }
    core->workers[index] = worker;
    core->peers[index] = auth;
    *stream = native;
    char relay[96] = {0};
    if (strcmp(auth.cohort, auth.context) && strcmp(auth.mode, "off"))
        snprintf(relay, sizeof relay, ":relay-binary %s\n\n", core->relay_binary);
    snprintf(welcome,448,":session %s\n\n:scope %s\n\n%s%s%s%s%s%s%s:ready\n\n",worker.session,scope,
        auth.negotiated?":ir hh-ir/2\n\n":"",*auth.catalog?":catalog ":"",auth.catalog,*auth.catalog?"\n\n":"",
        hh_lstm_worker(engine) && strcmp(auth.cohort,auth.context)?":lstm-telemetry " MGEN_LSTM_TELEMETRY_SCHEMA "\n\n":"",relay,
        strcmp(auth.cohort,auth.context)?":lineage " HH_LINEAGE_PROTOCOL "\n\n":"");
    changed(core);
    return 204;
}

static const char *text_field(json_object *obj, const char *key)
{
    json_object *value = NULL;
    if (!json_object_object_get_ex(obj, key, &value) || !json_object_is_type(value, json_type_string)) return "";
    const char *s = json_object_get_string(value);
    return strlen(s) == (size_t)json_object_get_string_len(value) ? s : "";
}

static bool acknowledge(HhCore *core, int self, const unsigned char *body, size_t length)
{
    if (length != 9 || body[0] >= WORKERS) return false;
    const int source = body[0];
    uint64_t sequence = 0;
    for (size_t i = 1; i < length; ++i) sequence = (sequence << 8) | body[i];
    Worker *peer = &core->workers[self];
    if (source == self || !sequence || sequence > (uint64_t)peer->sequence[source]) return false;
    if ((int64_t)sequence != peer->pending[source]) return true;
    const HhPeer *target = &core->peers[self];
    int64_t confirmed_at;
    if (!hh_archive_ack(core->db, target, peer->pending_id[source], peer->pending_delivery[source], &confirmed_at)) return false;
    peer->pending[source] = 0;
    peer->pending_id[source][0] = 0;
    return true;
}
static void deliver(HhCore *core)
{
    for(int t=0;t<WORKERS;t++) {
        Worker *peer=&core->workers[t];
        if(!writable(peer->stream)) continue;
        for(unsigned direction=0;direction<2 && writable(peer->stream);direction++) {
            if(direction && strcmp(core->peers[t].selector,"adaptive")) continue;
            json_object *credit=hh_archive_feedback(core->db,&core->peers[t],peer->feedback[direction],direction!=0);
            if(!credit) continue;
            const char *data=json_object_to_json_string_ext(credit,JSON_C_TO_STRING_PLAIN);
            size_t capacity=strlen(data)+16;
            char *frame=malloc(capacity);
            if(frame) {
                snprintf(frame,capacity,direction?":selector %s\n\n":":feedback %s\n\n",data);
                if(write_frame(peer->stream,frame)) peer->feedback[direction]=json_object_get_int64(json_object_object_get(credit,"revision"));
                free(frame);
            }
            json_object_put(credit);
        }
        for(int src=0;src<WORKERS && writable(peer->stream);src++) {
            if(!(core->peers[t].edge_mask & (hh_edge((unsigned)src,(unsigned)t))) || !strcmp(core->peers[t].mode,"off") ||
               src==t || peer->pending[src] || peer->sequence[src]>=max_sequence) continue;
            json_object *msg=hh_archive_next(core->db,&core->peers[t],src);
            if(!msg) continue;
            int64_t seq=peer->sequence[src]+1;
            json_object_object_add(msg,"source",json_object_new_string(hh_worker_name((unsigned)src)));
            json_object_object_add(msg,"seq",json_object_new_int64(seq));
            const char *data=json_object_to_json_string_ext(msg,JSON_C_TO_STRING_PLAIN);
            size_t length=strlen(data);
            if(length<HH_MAX_BODY+384) {
                char *frame=malloc(length+9);
                if(frame) {
                    snprintf(frame,length+9,"data:%s\n\n",data);
                    if(write_frame(peer->stream,frame)) {
                        peer->pending[src]=peer->sequence[src]=seq;
                        snprintf(peer->pending_id[src],65,"%s",text_field(msg,"offer_id"));
                        snprintf(peer->pending_delivery[src],65,"%s",text_field(msg,"component_sha256"));
                    }
                    free(frame);
                }
            }
            json_object_put(msg);
        }
    }
}
int hh_core_post(HhCore *core, unsigned source, unsigned kind, const char *body, size_t length, json_object **reply)
{
    if (source >= WORKERS || !core->workers[source].stream) return 409;
    const HhPeer *peer = &core->peers[source];
    if (kind == HH_WIRE_ACK) {
        if (!acknowledge(core, (int)source, (const unsigned char *)body, length)) return 503;
        changed(core);
        return 204;
    }
    if (kind == HH_WIRE_LINEAGE_RESTORE) {
        if (length || !strcmp(peer->cohort, peer->context)) return 403;
        *reply = hh_archive_lineage_state(core->db, peer);
        return *reply ? 200 : 503;
    }
    if (!length || length > HH_MAX_BODY || memchr(body, 0, length)) {
        return length > HH_MAX_BODY ? 413 : 400;
    }
    struct json_tokener *parser = json_tokener_new_ex(128);
    if (!parser) {
        return 503;
    }
    json_tokener_set_flags(parser, JSON_TOKENER_STRICT);
    json_object *object = json_tokener_parse_ex(parser, body, (int)length);
    bool parsed = json_tokener_get_error(parser) == json_tokener_success && json_tokener_get_parse_end(parser) == length;
    json_tokener_free(parser);
    int status = 400;
    bool registry_only = false;
    if (parsed) {
        switch (kind) {
        case HH_WIRE_OFFER: {
            HhOfferResult result = hh_archive_offer(core->db, peer, object);
            status = result.status;
            break;
        }
        case HH_WIRE_LOCAL_OPERATIONS: {
            registry_only = !strcmp(peer->cohort, peer->context);
            sqlite3 *registry = registry_only ? core->live_db : core->db;
            status = registry ? hh_archive_local_operations(registry, peer, object) : 422;
            break;
        }
        case HH_WIRE_OPPORTUNITIES:
            status = hh_archive_opportunities(core->db, peer, object);
            break;
        case HH_WIRE_ATTEMPT:
        case HH_WIRE_OUTCOME:
            status = hh_archive_event(core->db, peer, object, kind == HH_WIRE_OUTCOME);
            if (kind == HH_WIRE_OUTCOME && (status == 410 || status == 422))
                status = hh_archive_rejection(core->db, peer, object, status);
            break;
        }
    }
    json_object_put(object);
    if (status == 204 && !registry_only && kind != HH_WIRE_OPPORTUNITIES) changed(core);
    return status;
}
