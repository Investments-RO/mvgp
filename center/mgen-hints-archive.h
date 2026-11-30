#ifndef MGEN_HINTS_ARCHIVE_H
#define MGEN_HINTS_ARCHIVE_H
#include "mgen-hints-catalog.h"
#include "mgen-hints-wire.h"
#include "mvhh.h"

#include <stdbool.h>
#include <stdint.h>
#include <json-c/json.h>
#include <sqlite3.h>

enum { HH_MAX_BODY=786432, HH_OFFER_TTL=86400, HH_LEASE_SECONDS=3600 };

typedef struct {
    int64_t from,until,family_limit_ns,initial_cost_ns,receiver_total_ns,independent_floor_ns;
    int index, years[HH_MAX_YEARS], count, cost_version;
    bool negotiated;
    unsigned edge_mask;
    char catalog[65],catalog_definition[HH_CATALOG_SIZE];
    char scope[65], context[65], generation[37], inbox[37], binary[65], labels[65], mode[16], selector[16], cohort[65];
} HhPeer;

typedef enum {
    HH_OFFER_FRAME, HH_OFFER_JSON, HH_OFFER_ENVELOPE, HH_OFFER_SCOPE, HH_OFFER_IDENTITY,
    HH_OFFER_DEVELOPMENT, HH_OFFER_DESCRIPTOR, HH_OFFER_EXECUTABLE, HH_OFFER_FAMILY,
    HH_OFFER_ADMISSION_PENDING, HH_OFFER_WITHDRAWN, HH_OFFER_PARENT_WITHDRAWN,
    HH_OFFER_ANCESTRY, HH_OFFER_ANCESTRY_PENDING, HH_OFFER_CONFLICT,
    HH_OFFER_BACKPRESSURE, HH_OFFER_RESOURCE, HH_OFFER_STORAGE, HH_OFFER_REASONS
} HhOfferReason;

typedef struct {
    int status;
    HhOfferReason reason;
} HhOfferResult;

typedef struct {
    int source, target;
    int64_t at;
} HhDelivery;

bool hh_archive_prepare(void);
sqlite3 *hh_archive_open(bool operational);
sqlite3 *hh_archive_open_live(bool prepare);
sqlite3 *hh_archive_open_admission(bool prepare);
int hh_archive_admissions(sqlite3 *db, unsigned worker, const char *generation, const char *context,
                          unsigned operation, const unsigned char nonce[HH_ADMISSION_NONCE],
                          const unsigned char *entries, const unsigned char *ordinals, size_t count,
                          unsigned char *decisions);
int hh_archive_work_policy(sqlite3 *db,const HhPeer *peer);
HhOfferResult hh_archive_offer(sqlite3 *db,const HhPeer *peer,json_object *offer);
int hh_archive_event(sqlite3 *db,const HhPeer *peer,json_object *event,bool completion);
int hh_archive_rejection(sqlite3 *db,const HhPeer *peer,json_object *event,int status);
int hh_archive_local_operations(sqlite3 *db,const HhPeer *peer,json_object *packet);
json_object *hh_archive_lineage_state(sqlite3 *db,const HhPeer *peer);
int hh_archive_opportunities(sqlite3 *db,const HhPeer *peer,json_object *packet);
json_object *hh_archive_next(sqlite3 *db,const HhPeer *peer,int source);
bool hh_archive_ack(sqlite3 *db,const HhPeer *peer,const char *offer_id,const char *delivery,int64_t *confirmed_at);
bool hh_archive_latest_delivery(sqlite3 *db,const HhPeer *peer,HhDelivery *delivery);
void hh_archive_prune(sqlite3 *db);
void hh_archive_prune_live(sqlite3 *db);
json_object *hh_archive_feedback(sqlite3 *db,const HhPeer *peer,int64_t since,bool receiving);
json_object *hh_archive_traffic(sqlite3 *db,const HhPeer peers[HH_WORKERS]);
json_object *hh_archive_edges(sqlite3 *db,const HhPeer peers[HH_WORKERS]);
json_object *hh_archive_receiver_work(sqlite3 *db,const HhPeer peers[HH_WORKERS]);

#endif
