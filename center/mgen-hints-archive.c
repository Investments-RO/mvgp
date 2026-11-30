#define _POSIX_C_SOURCE 200809L
#include "mgen-hints-archive.h"

#include <math.h>
#include <inttypes.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *database_path="archive.sqlite";
static const char *attach_evidence="ATTACH DATABASE 'research.sqlite' AS evidence";
static const char *const modes[]={"exact","variation","component","reuse"};
static const char *const outcomes[]={"evaluated","cached","trained","retained","duplicate","incompatible","no_budget","no_variation","unknown","abandoned","placebo"};
enum { HH_LIVE_DEVELOPMENT_TTL=3600, HH_LIVE_DEVELOPMENT_PRUNE=16, HH_LIVE_DEVELOPMENT_INGEST_PRUNE=2,
       HH_LIVE_DEVELOPMENT_MAX_PAGES=2097152, HH_LIVE_DEVELOPMENT_RESERVE_PAGES=4096 };
static const char development_tables[]=
    "CREATE TABLE IF NOT EXISTS evidence.local_operations(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
    "start INTEGER NOT NULL,end INTEGER NOT NULL,body TEXT NOT NULL,received INTEGER NOT NULL,PRIMARY KEY(scope,target,generation,start)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS evidence.development_outcomes(context TEXT NOT NULL,evaluation_key TEXT NOT NULL,"
    "label_profile TEXT NOT NULL,binary TEXT NOT NULL,observed_from INTEGER NOT NULL,observed_until INTEGER NOT NULL,"
    "economic_digest TEXT NOT NULL,scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
    "batch_start INTEGER NOT NULL,row_index INTEGER NOT NULL,source TEXT NOT NULL,event_id TEXT NOT NULL,"
    "PRIMARY KEY(scope,target,generation,batch_start,row_index),UNIQUE(scope,target,generation,event_id)) WITHOUT ROWID;"
    "CREATE INDEX IF NOT EXISTS evidence.development_outcome_lookup ON development_outcomes("
    "context,evaluation_key,label_profile,binary,observed_from,observed_until,source,economic_digest);";
static const char lineage_tables[]=
    "CREATE TABLE IF NOT EXISTS evidence.lineage_batches(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
    "start INTEGER NOT NULL,end INTEGER NOT NULL,digest TEXT NOT NULL,transport_epoch TEXT NOT NULL,transport_binary TEXT NOT NULL,"
    "PRIMARY KEY(scope,target,generation,start)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS evidence.lineage_event_index(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
    "process TEXT NOT NULL,sequence INTEGER NOT NULL,event_id TEXT NOT NULL,at_ns INTEGER NOT NULL,kind TEXT NOT NULL,"
    "batch_start INTEGER NOT NULL,row_index INTEGER NOT NULL,digest TEXT NOT NULL,"
    "PRIMARY KEY(scope,target,generation,process,sequence),UNIQUE(scope,target,generation,batch_start,row_index)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS evidence.lineage_processes(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
    "process TEXT NOT NULL,study_replica TEXT NOT NULL,invocation TEXT NOT NULL,"
    "PRIMARY KEY(scope,target,generation,process)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS evidence.lineage_batch_wire(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
    "start INTEGER NOT NULL,digest TEXT NOT NULL,PRIMARY KEY(scope,target,generation,start)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS evidence.lineage_training(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
    "context TEXT NOT NULL,model TEXT NOT NULL,binary TEXT NOT NULL,step INTEGER NOT NULL,digest TEXT NOT NULL,"
    "image TEXT NOT NULL,event_id TEXT NOT NULL,PRIMARY KEY(scope,target,generation)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS evidence.lineage_training_exposures(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
    "attempt TEXT NOT NULL,commit_event TEXT NOT NULL,result_event TEXT NOT NULL,targets INTEGER NOT NULL,"
    "PRIMARY KEY(scope,target,generation,attempt)) WITHOUT ROWID;";
static const char live_development_tables[]=
    "CREATE TABLE IF NOT EXISTS evidence.live_development_batches(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
    "start INTEGER NOT NULL,expires INTEGER NOT NULL,PRIMARY KEY(scope,target,generation,start)) WITHOUT ROWID;"
    "CREATE INDEX IF NOT EXISTS evidence.live_development_expiry ON live_development_batches(expires);"
    "CREATE TABLE IF NOT EXISTS evidence.live_development_receipts(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
    "start INTEGER NOT NULL,end INTEGER NOT NULL,digest TEXT NOT NULL,PRIMARY KEY(scope,target,generation)) WITHOUT ROWID;"
    "CREATE TRIGGER IF NOT EXISTS evidence.hh_expire_live_development AFTER DELETE ON live_development_batches BEGIN "
    "DELETE FROM development_outcomes WHERE scope=OLD.scope AND target=OLD.target AND generation=OLD.generation AND batch_start=OLD.start;"
    "DELETE FROM local_operations WHERE scope=OLD.scope AND target=OLD.target AND generation=OLD.generation AND start=OLD.start;END;";
static const char tables[]=
    "PRAGMA journal_mode=WAL; PRAGMA max_page_count=131072; BEGIN IMMEDIATE;"
    "CREATE TABLE IF NOT EXISTS offers("
    "id TEXT PRIMARY KEY,scope TEXT NOT NULL,source INTEGER NOT NULL,generation TEXT NOT NULL,strategy_id TEXT NOT NULL,"
    "archive TEXT NOT NULL,family TEXT NOT NULL,margin INTEGER NOT NULL,created INTEGER NOT NULL,"
    "active INTEGER NOT NULL DEFAULT 1,body TEXT NOT NULL);"
    "CREATE INDEX IF NOT EXISTS available ON offers(scope,source,active,created);"
    "CREATE INDEX IF NOT EXISTS families ON offers(scope,source,archive,family,active);"
    "CREATE TABLE IF NOT EXISTS receipts(offer_id TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,delivery TEXT NOT NULL,at INTEGER NOT NULL,"
    "PRIMARY KEY(offer_id,target,generation,delivery));"
    "CREATE TABLE IF NOT EXISTS components(scope TEXT NOT NULL,source INTEGER NOT NULL,id TEXT NOT NULL,role TEXT NOT NULL,kind TEXT NOT NULL,"
    "offer_id TEXT NOT NULL,margin INTEGER NOT NULL,created INTEGER NOT NULL,PRIMARY KEY(scope,source,id));"
    "CREATE INDEX IF NOT EXISTS component_offers ON components(offer_id);"
    "CREATE TABLE IF NOT EXISTS attempts(id TEXT PRIMARY KEY,scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
    "source INTEGER NOT NULL,offer_id TEXT NOT NULL,donor_id TEXT NOT NULL,mode TEXT NOT NULL,reserved INTEGER NOT NULL,"
    "finished INTEGER,candidate_id TEXT,outcome TEXT,eligible INTEGER,margin INTEGER,elapsed_cost_ns INTEGER,fidelity TEXT,body TEXT,selector TEXT NOT NULL,propensity REAL NOT NULL,opportunities INTEGER NOT NULL,reservation TEXT NOT NULL);"
    "CREATE INDEX IF NOT EXISTS by_receiver ON attempts(scope,target,generation,source,mode);"
    "CREATE INDEX IF NOT EXISTS attempt_donor ON attempts(donor_id);"
    "CREATE INDEX IF NOT EXISTS attempt_candidate ON attempts(candidate_id) WHERE candidate_id IS NOT NULL;"
    "CREATE INDEX IF NOT EXISTS leases ON attempts(offer_id,target,generation,mode);"
    "CREATE INDEX IF NOT EXISTS attempt_expiry ON attempts(reserved);"
    "CREATE INDEX IF NOT EXISTS inactive_offers ON offers(active,created);"
    "CREATE TABLE IF NOT EXISTS retirement(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,first_reserved INTEGER NOT NULL,"
    "last_reserved INTEGER NOT NULL,attempts INTEGER NOT NULL,PRIMARY KEY(scope,target,generation)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS outcome_counts(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,source INTEGER NOT NULL,"
    "mode TEXT NOT NULL,outcome TEXT NOT NULL,eligible INTEGER NOT NULL,fidelity TEXT NOT NULL,n INTEGER NOT NULL,elapsed INTEGER NOT NULL,"
    "PRIMARY KEY(scope,target,generation,source,mode,outcome,eligible,fidelity)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS transport_counts(scope TEXT NOT NULL,source INTEGER NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,n INTEGER NOT NULL,"
    "PRIMARY KEY(scope,source,target,generation)) WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS withdrawn(id TEXT PRIMARY KEY,expires INTEGER NOT NULL) WITHOUT ROWID;"
    "CREATE INDEX IF NOT EXISTS withdrawn_expiry ON withdrawn(expires);"
    "CREATE TABLE IF NOT EXISTS late_children(id TEXT PRIMARY KEY,scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
    "offer_id TEXT NOT NULL,donor_id TEXT NOT NULL,candidate_id TEXT NOT NULL,expires INTEGER NOT NULL) WITHOUT ROWID;"
    "CREATE INDEX IF NOT EXISTS late_children_expiry ON late_children(expires);"
    "CREATE TABLE IF NOT EXISTS upgrades(version INTEGER PRIMARY KEY);"
    "INSERT INTO outcome_counts SELECT scope,target,generation,source,mode,coalesce(outcome,'unfinished'),coalesce(eligible,0),coalesce(fidelity,''),"
    "count(*),coalesce(sum(elapsed_cost_ns),0) FROM attempts WHERE NOT EXISTS(SELECT 1 FROM upgrades WHERE version=1) "
    "GROUP BY scope,target,generation,source,mode,outcome,eligible,fidelity;"
    "INSERT INTO transport_counts SELECT scope,source,-1,generation,count(*) FROM offers WHERE NOT EXISTS(SELECT 1 FROM upgrades WHERE version=1) "
    "GROUP BY scope,source,generation;"
    "INSERT INTO transport_counts SELECT o.scope,o.source,r.target,r.generation,count(DISTINCT r.offer_id) FROM receipts r JOIN offers o ON o.id=r.offer_id "
    "WHERE NOT EXISTS(SELECT 1 FROM upgrades WHERE version=1) GROUP BY o.scope,o.source,r.target,r.generation;"
    "INSERT OR IGNORE INTO upgrades VALUES(1);"
    "CREATE TRIGGER IF NOT EXISTS hh_count_offer AFTER INSERT ON offers BEGIN INSERT INTO transport_counts VALUES(NEW.scope,NEW.source,-1,NEW.generation,1) "
    "ON CONFLICT DO UPDATE SET n=n+1; END;"
    "CREATE TRIGGER IF NOT EXISTS hh_count_receipt AFTER INSERT ON receipts WHEN NOT EXISTS(SELECT 1 FROM receipts WHERE offer_id=NEW.offer_id "
    "AND target=NEW.target AND generation=NEW.generation AND delivery<>NEW.delivery) BEGIN "
    "INSERT INTO transport_counts SELECT o.scope,o.source,NEW.target,NEW.generation,1 FROM offers o WHERE o.id=NEW.offer_id "
    "ON CONFLICT DO UPDATE SET n=n+1; END;"
    "CREATE TRIGGER IF NOT EXISTS hh_count_reservation AFTER INSERT ON attempts BEGIN "
    "INSERT INTO outcome_counts VALUES(NEW.scope,NEW.target,NEW.generation,NEW.source,NEW.mode,'unfinished',0,'',1,0) ON CONFLICT DO UPDATE SET n=n+1; END;"
    "CREATE TRIGGER IF NOT EXISTS hh_count_outcome AFTER UPDATE OF finished ON attempts WHEN OLD.finished IS NULL AND NEW.finished IS NOT NULL BEGIN "
    "UPDATE outcome_counts SET n=n-1 WHERE scope=OLD.scope AND target=OLD.target AND generation=OLD.generation AND source=OLD.source "
    "AND mode=OLD.mode AND outcome='unfinished' AND eligible=0 AND fidelity='';"
    "INSERT INTO outcome_counts VALUES(NEW.scope,NEW.target,NEW.generation,NEW.source,NEW.mode,NEW.outcome,NEW.eligible,coalesce(NEW.fidelity,''),1,NEW.elapsed_cost_ns) "
    "ON CONFLICT DO UPDATE SET n=n+1,elapsed=elapsed+excluded.elapsed; END;"
    "DROP TRIGGER IF EXISTS hh_retire_attempt;"
    "CREATE TRIGGER IF NOT EXISTS hh_retire_offer AFTER DELETE ON offers BEGIN "
    "DELETE FROM receipts WHERE offer_id=OLD.id;"
    "INSERT INTO withdrawn VALUES(OLD.id,OLD.created+172800) ON CONFLICT DO NOTHING; END;"
    "COMMIT;";
static unsigned family_capacity=4,archive_capacity=72;
static bool diversified=true;
static sqlite3 *open_db(int flags)
{
    sqlite3 *db=NULL;
    if(sqlite3_open_v2(database_path,&db,flags,NULL)==SQLITE_OK && sqlite3_busy_timeout(db,100)==SQLITE_OK) return db;
    if(db) sqlite3_close(db);
    return NULL;
}
static const char feedback_triggers[]=
    "CREATE TRIGGER hh_source_feedback AFTER UPDATE OF finished ON attempts WHEN OLD.finished IS NULL AND NEW.finished IS NOT NULL BEGIN "
    "INSERT INTO source_feedback SELECT NEW.scope,o.source,o.generation,(CASE WHEN o.archive='elite' THEN 'E:' ELSE 'F:' END)||o.family,"
    "NEW.target,NEW.mode,1,NEW.eligible,coalesce(NEW.elapsed_cost_ns,0),NEW.utility IS NOT NULL,coalesce(NEW.utility,0),coalesce(NEW.utility*NEW.utility,0),(SELECT coalesce(max(revision),0)+1 FROM source_feedback),"
    "'',NEW.outcome,NEW.id,NEW.offer_id FROM offers o WHERE o.id=NEW.offer_id ON CONFLICT(scope,source,generation,family,target,mode) DO UPDATE SET "
    "samples=samples+1,eligible=eligible+excluded.eligible,elapsed=elapsed+excluded.elapsed,n_gain=n_gain+excluded.n_gain,gain=gain+excluded.gain,gain2=gain2+excluded.gain2,revision=excluded.revision,latest='',state=excluded.state,attempt_id=excluded.attempt_id,offer_id=excluded.offer_id; END;"
    "CREATE TRIGGER hh_detach_feedback_body BEFORE DELETE ON attempts WHEN OLD.body IS NOT NULL BEGIN "
    "UPDATE source_feedback SET latest=OLD.body WHERE attempt_id=OLD.id AND latest=''; END;";

bool hh_archive_prepare(void)
{
    sqlite3 *db=open_db(SQLITE_OPEN_READWRITE|SQLITE_OPEN_CREATE);
    if(!db) return false;
    bool ok=sqlite3_exec(db,tables,NULL,NULL,NULL)==SQLITE_OK;
    if(ok) ok=sqlite3_exec(db,"BEGIN IMMEDIATE",NULL,NULL,NULL)==SQLITE_OK;
    sqlite3_stmt *version=NULL;
    if(ok) ok=sqlite3_prepare_v2(db,"SELECT EXISTS(SELECT 1 FROM upgrades WHERE version=2)",-1,&version,NULL)==SQLITE_OK &&
              sqlite3_step(version)==SQLITE_ROW;
    bool upgrade=ok && !sqlite3_column_int(version,0);
    sqlite3_finalize(version);
    if(upgrade) ok=sqlite3_exec(db,
        "ALTER TABLE receipts ADD COLUMN inbox TEXT NOT NULL DEFAULT '';"
        "ALTER TABLE attempts ADD COLUMN expires INTEGER;"
        "ALTER TABLE attempts ADD COLUMN outcome_digest TEXT;"
        "ALTER TABLE offers ADD COLUMN binary TEXT NOT NULL DEFAULT '';"
        "ALTER TABLE attempts ADD COLUMN budget TEXT;"
        "CREATE TABLE semantic_quota(budget TEXT NOT NULL,target INTEGER NOT NULL,mode TEXT NOT NULL,donor_id TEXT NOT NULL,"
        "used INTEGER NOT NULL,PRIMARY KEY(budget,target,mode,donor_id)) WITHOUT ROWID;"
        "CREATE TRIGGER hh_semantic_reserve AFTER INSERT ON attempts WHEN NEW.budget IS NOT NULL BEGIN INSERT INTO semantic_quota "
        "VALUES(NEW.budget,NEW.target,NEW.mode,NEW.donor_id,1) ON CONFLICT DO UPDATE SET used=used+1; END;"
        "CREATE TRIGGER hh_semantic_release AFTER UPDATE OF finished ON attempts WHEN NEW.budget IS NOT NULL AND OLD.finished IS NULL "
        "AND NEW.finished IS NOT NULL AND NEW.outcome IN('expired','abandoned') BEGIN UPDATE semantic_quota SET used=used-1 WHERE "
        "budget=NEW.budget AND target=NEW.target AND mode=NEW.mode AND donor_id=NEW.donor_id; END;"
        "ALTER TABLE attempts ADD COLUMN utility REAL;"
        "ALTER TABLE attempts ADD COLUMN local_parent TEXT;"
        "ALTER TABLE attempts ADD COLUMN local_parent_kind TEXT;"
        "CREATE INDEX attempt_local_parent ON attempts(local_parent,local_parent_kind) WHERE local_parent IS NOT NULL;"
        "ALTER TABLE attempts ADD COLUMN family TEXT;"
        "ALTER TABLE attempts ADD COLUMN forecast INTEGER;"
        "CREATE TABLE work_policy(scope TEXT PRIMARY KEY,cap INTEGER NOT NULL,initial INTEGER NOT NULL) WITHOUT ROWID;"
        "CREATE TABLE family_work(scope TEXT NOT NULL,target INTEGER NOT NULL,family TEXT NOT NULL,mode TEXT NOT NULL,"
        "reserved INTEGER NOT NULL,charged INTEGER NOT NULL,measured INTEGER NOT NULL,samples INTEGER NOT NULL,denied INTEGER NOT NULL,"
        "PRIMARY KEY(scope,target,family,mode)) WITHOUT ROWID;"
        "CREATE TRIGGER hh_work_claim AFTER INSERT ON attempts WHEN NEW.forecast IS NOT NULL BEGIN INSERT INTO family_work "
        "VALUES(NEW.scope,NEW.target,NEW.family,NEW.mode,NEW.forecast,0,0,0,0) ON CONFLICT DO UPDATE SET reserved=reserved+NEW.forecast; END;"
        "CREATE TRIGGER hh_work_settle AFTER UPDATE OF finished ON attempts WHEN OLD.finished IS NULL AND NEW.finished IS NOT NULL "
        "AND NEW.forecast IS NOT NULL BEGIN UPDATE family_work SET reserved=reserved-NEW.forecast,"
        "charged=charged+(CASE WHEN NEW.outcome IN('expired','abandoned') THEN NEW.forecast ELSE NEW.elapsed_cost_ns END),"
        "measured=measured+(CASE WHEN NEW.outcome IN('expired','abandoned') THEN 0 ELSE NEW.elapsed_cost_ns END),"
        "samples=samples+(NEW.outcome NOT IN('expired','abandoned')) WHERE scope=NEW.scope AND target=NEW.target AND family=NEW.family AND mode=NEW.mode; END;"
        "CREATE TABLE adapter_fidelity(context TEXT NOT NULL,source INTEGER NOT NULL,target INTEGER NOT NULL,donor_binary TEXT NOT NULL,"
        "receiver_binary TEXT NOT NULL,labels TEXT NOT NULL,matched INTEGER NOT NULL,diverged INTEGER NOT NULL,"
        "PRIMARY KEY(context,source,target,donor_binary,receiver_binary,labels)) WITHOUT ROWID;"
        "CREATE TABLE source_feedback(scope TEXT NOT NULL,source INTEGER NOT NULL,generation TEXT NOT NULL,family TEXT NOT NULL,"
        "target INTEGER NOT NULL,mode TEXT NOT NULL,samples INTEGER NOT NULL,eligible INTEGER NOT NULL,elapsed INTEGER NOT NULL,"
        "n_gain INTEGER NOT NULL,gain REAL NOT NULL,gain2 REAL NOT NULL,revision INTEGER NOT NULL UNIQUE,latest TEXT NOT NULL,state TEXT NOT NULL,attempt_id TEXT NOT NULL,offer_id TEXT NOT NULL,PRIMARY KEY(scope,source,generation,family,target,mode)) WITHOUT ROWID;"
        "CREATE INDEX feedback_delivery ON source_feedback(scope,source,generation,revision);"
        "CREATE INDEX receiver_utility ON source_feedback(scope,target,revision);"
        "CREATE TABLE compact_receipts(id TEXT PRIMARY KEY,digest TEXT NOT NULL,expires INTEGER NOT NULL) WITHOUT ROWID;"
        "CREATE INDEX compact_receipt_expiry ON compact_receipts(expires);"
        "CREATE TRIGGER retain_completion AFTER DELETE ON attempts WHEN OLD.outcome_digest IS NOT NULL AND OLD.finished>strftime('%s','now')-2592000 BEGIN "
        "INSERT OR IGNORE INTO compact_receipts VALUES(OLD.id,OLD.outcome_digest,OLD.finished+2592000); END;"
        "UPDATE attempts SET expires=reserved+3600 WHERE finished IS NULL;"
        "CREATE INDEX active_expiry ON attempts(expires) WHERE finished IS NULL;"
        "INSERT INTO upgrades VALUES(2);",NULL,NULL,NULL)==SQLITE_OK;
    version=NULL;
    if(ok) ok=sqlite3_prepare_v2(db,"SELECT EXISTS(SELECT 1 FROM upgrades WHERE version=3)",-1,&version,NULL)==SQLITE_OK &&
              sqlite3_step(version)==SQLITE_ROW;
    upgrade=ok && !sqlite3_column_int(version,0);
    sqlite3_finalize(version);
    if(upgrade) ok=sqlite3_exec(db,"DROP TRIGGER IF EXISTS hh_source_feedback;"
        "CREATE INDEX IF NOT EXISTS feedback_attempt ON source_feedback(attempt_id);"
        "UPDATE source_feedback SET latest='' WHERE latest<>'' AND EXISTS(SELECT 1 FROM attempts a WHERE a.id=source_feedback.attempt_id AND a.body=source_feedback.latest);",
        NULL,NULL,NULL)==SQLITE_OK && sqlite3_exec(db,feedback_triggers,NULL,NULL,NULL)==SQLITE_OK &&
        sqlite3_exec(db,"INSERT INTO upgrades VALUES(3);",NULL,NULL,NULL)==SQLITE_OK;
    version=NULL;
    if(ok) ok=sqlite3_prepare_v2(db,"SELECT EXISTS(SELECT 1 FROM upgrades WHERE version=5)",-1,&version,NULL)==SQLITE_OK &&
              sqlite3_step(version)==SQLITE_ROW;
    upgrade=ok && !sqlite3_column_int(version,0);
    sqlite3_finalize(version);
    if(upgrade) ok=sqlite3_exec(db,
        "ALTER TABLE work_policy ADD COLUMN receiver_total INTEGER NOT NULL DEFAULT 0;"
        "ALTER TABLE work_policy ADD COLUMN independent_floor INTEGER NOT NULL DEFAULT 0;"
        "ALTER TABLE work_policy ADD COLUMN cost_version INTEGER NOT NULL DEFAULT 0;"
        "INSERT INTO upgrades VALUES(5);",NULL,NULL,NULL)==SQLITE_OK;
    version=NULL;
    if(ok) ok=sqlite3_prepare_v2(db,"SELECT EXISTS(SELECT 1 FROM upgrades WHERE version=6)",-1,&version,NULL)==SQLITE_OK &&
              sqlite3_step(version)==SQLITE_ROW;
    upgrade=ok && !sqlite3_column_int(version,0);
    sqlite3_finalize(version);
    if(upgrade) ok=sqlite3_exec(db,
        "DROP TRIGGER hh_work_settle;"
        "CREATE TRIGGER hh_work_settle AFTER UPDATE OF finished ON attempts WHEN OLD.finished IS NULL AND NEW.finished IS NOT NULL "
        "AND NEW.forecast IS NOT NULL BEGIN UPDATE family_work SET reserved=reserved-NEW.forecast,"
        "charged=charged+(CASE WHEN NEW.outcome IN('expired','abandoned') THEN NEW.forecast "
        "WHEN EXISTS(SELECT 1 FROM work_policy WHERE scope=NEW.scope AND cost_version=3) THEN 0 ELSE NEW.elapsed_cost_ns END),"
        "measured=measured+(CASE WHEN NEW.outcome IN('expired','abandoned') OR "
        "EXISTS(SELECT 1 FROM work_policy WHERE scope=NEW.scope AND cost_version=3) THEN 0 ELSE NEW.elapsed_cost_ns END),"
        "samples=samples+(NEW.outcome NOT IN('expired','abandoned')) WHERE scope=NEW.scope AND target=NEW.target AND family=NEW.family AND mode=NEW.mode; END;"
        "INSERT INTO upgrades VALUES(6);",NULL,NULL,NULL)==SQLITE_OK;
    if(ok) ok=sqlite3_exec(db,"COMMIT",NULL,NULL,NULL)==SQLITE_OK;
    if(ok) ok=sqlite3_exec(db,attach_evidence,NULL,NULL,NULL)==SQLITE_OK &&
        sqlite3_exec(db,"PRAGMA evidence.journal_mode=WAL; BEGIN IMMEDIATE;"
          "CREATE TABLE IF NOT EXISTS study_scopes(scope TEXT PRIMARY KEY,cohort TEXT NOT NULL) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS ancestry(scope TEXT NOT NULL,child TEXT NOT NULL,parent TEXT NOT NULL,source INTEGER NOT NULL,"
          "generation TEXT NOT NULL,family TEXT NOT NULL,target INTEGER NOT NULL,mode TEXT NOT NULL,component TEXT,at INTEGER NOT NULL,"
          "PRIMARY KEY(scope,child,parent)) WITHOUT ROWID;"
          "CREATE INDEX IF NOT EXISTS ancestry_time ON ancestry(at);"
          "CREATE TABLE IF NOT EXISTS ancestral_gain(scope TEXT NOT NULL,source INTEGER NOT NULL,generation TEXT NOT NULL,family TEXT NOT NULL,"
          "target INTEGER NOT NULL,mode TEXT NOT NULL,weight REAL NOT NULL,gain REAL NOT NULL,PRIMARY KEY(scope,source,generation,family,target,mode)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS evidence.credit_paths(scope TEXT NOT NULL,attempt_id TEXT NOT NULL,ancestor TEXT NOT NULL,depth INTEGER NOT NULL,"
          "weight REAL NOT NULL,gain REAL NOT NULL,PRIMARY KEY(scope,attempt_id,ancestor)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS transfer_stalls(scope TEXT NOT NULL,source INTEGER NOT NULL,target INTEGER NOT NULL,receiver TEXT NOT NULL,"
          "family TEXT NOT NULL,mode TEXT NOT NULL,streak INTEGER NOT NULL,donor_margin INTEGER NOT NULL,until_at INTEGER NOT NULL,"
          "PRIMARY KEY(scope,source,target,receiver,family,mode)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS adapter_catalogs(digest TEXT PRIMARY KEY,definition TEXT NOT NULL) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS offer_catalogs(offer_id TEXT PRIMARY KEY,catalog TEXT NOT NULL) WITHOUT ROWID;"
          "CREATE TRIGGER IF NOT EXISTS remove_offer_catalog AFTER DELETE ON offers BEGIN DELETE FROM offer_catalogs WHERE offer_id=OLD.id;END;"
          "CREATE TABLE IF NOT EXISTS evidence.archive_policies(scope TEXT PRIMARY KEY,ordering TEXT NOT NULL,family_capacity INTEGER NOT NULL,"
          "archive_capacity INTEGER NOT NULL,behavior TEXT NOT NULL) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS evidence.family_work_receipts(attempt_id TEXT NOT NULL,phase TEXT NOT NULL,at INTEGER NOT NULL,"
          "scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,family TEXT NOT NULL,mode TEXT NOT NULL,"
          "forecast_ns INTEGER NOT NULL,relay_cpu_ns INTEGER,worker_elapsed_ns INTEGER,scoring_cpu_ns INTEGER,control_cpu_ns INTEGER,"
          "training_share_wall_ns INTEGER,worker_charged_ns INTEGER,outcome TEXT,PRIMARY KEY(attempt_id,phase,at)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS evidence.family_resource_work(attempt_id TEXT PRIMARY KEY,scope TEXT NOT NULL,"
          "target INTEGER NOT NULL,generation TEXT NOT NULL,model_cpu_ns INTEGER,model_gpu_stream_ns INTEGER,"
          "executor_cpu_ns INTEGER NOT NULL,preparation_cpu_ns INTEGER,base_ns INTEGER NOT NULL,resources_ns INTEGER NOT NULL,"
          "charge_ns INTEGER NOT NULL,forecast_floor INTEGER NOT NULL) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS evidence.hint_executables(scope TEXT NOT NULL,target INTEGER NOT NULL,"
          "generation TEXT NOT NULL,strategy TEXT NOT NULL,attempt_id TEXT NOT NULL,"
          "PRIMARY KEY(scope,target,generation,strategy)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS evidence.hint_executor_work(scope TEXT NOT NULL,target INTEGER NOT NULL,"
          "generation TEXT NOT NULL,work_id TEXT NOT NULL,attempt_id TEXT NOT NULL,cpu_ns INTEGER NOT NULL,"
          "PRIMARY KEY(scope,target,generation,work_id)) WITHOUT ROWID;"
          "CREATE INDEX IF NOT EXISTS evidence.hint_executor_attempt ON hint_executor_work(attempt_id);"
          "CREATE TABLE IF NOT EXISTS evidence.receiver_work_policy(scope TEXT PRIMARY KEY,cap_ns INTEGER NOT NULL,"
          "initial_ns INTEGER NOT NULL,total_ns INTEGER NOT NULL,independent_ns INTEGER NOT NULL,cost_version INTEGER NOT NULL) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS evidence.receiver_work_admissions(sequence INTEGER PRIMARY KEY,scope TEXT NOT NULL,target INTEGER NOT NULL,"
          "generation TEXT NOT NULL,attempt_id TEXT NOT NULL,at INTEGER NOT NULL,forecast_ns INTEGER NOT NULL,family_remaining_ns INTEGER NOT NULL,"
          "reserved_before_ns INTEGER NOT NULL,charged_before_ns INTEGER NOT NULL,admitted INTEGER NOT NULL CHECK(admitted IN(0,1)));"
          "CREATE INDEX IF NOT EXISTS evidence.receiver_work_window ON receiver_work_admissions(scope,target,generation,at,sequence);"
          "CREATE TABLE IF NOT EXISTS evidence.run_catalogs(scope TEXT NOT NULL,worker INTEGER NOT NULL,generation TEXT NOT NULL,epoch TEXT NOT NULL,"
          "catalog TEXT NOT NULL,definition TEXT NOT NULL,PRIMARY KEY(scope,worker,generation,epoch)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS offer_traits(id TEXT PRIMARY KEY,behavior TEXT NOT NULL,observed INTEGER NOT NULL) WITHOUT ROWID;"
          "CREATE TRIGGER IF NOT EXISTS delete_offer_traits AFTER DELETE ON offers BEGIN DELETE FROM offer_traits WHERE id=OLD.id;END;"
          "CREATE INDEX IF NOT EXISTS scope_strategy ON offers(scope,strategy_id,archive,active,created);"
          "CREATE TABLE IF NOT EXISTS fidelity_witness(scope TEXT NOT NULL,strategy TEXT NOT NULL,source INTEGER NOT NULL,target INTEGER NOT NULL,"
          "donor_binary TEXT NOT NULL,receiver_binary TEXT NOT NULL,labels TEXT NOT NULL,matched INTEGER NOT NULL,diverged INTEGER NOT NULL,"
          "PRIMARY KEY(scope,strategy,source,target,donor_binary,receiver_binary,labels)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS witness_shapes(scope TEXT NOT NULL,strategy TEXT NOT NULL,shape TEXT NOT NULL,PRIMARY KEY(scope,strategy)) WITHOUT ROWID;"
          "CREATE INDEX IF NOT EXISTS by_witness_shape ON witness_shapes(scope,shape);"
          "CREATE TRIGGER IF NOT EXISTS delete_unwitnessed_shape AFTER DELETE ON offers "
          "WHEN NOT EXISTS(SELECT 1 FROM offers WHERE scope=OLD.scope AND strategy_id=OLD.strategy_id) "
          "AND NOT EXISTS(SELECT 1 FROM fidelity_witness WHERE scope=OLD.scope AND strategy=OLD.strategy_id) BEGIN "
          "DELETE FROM witness_shapes WHERE scope=OLD.scope AND strategy=OLD.strategy_id; END;"
          "CREATE TABLE IF NOT EXISTS inbox_receipts(offer_id TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
          "delivery TEXT NOT NULL,inbox TEXT NOT NULL,at INTEGER NOT NULL,PRIMARY KEY(offer_id,target,generation,delivery,inbox)) WITHOUT ROWID;"
          "CREATE INDEX IF NOT EXISTS inbox_generation ON inbox_receipts(generation,at);"
          "CREATE TRIGGER IF NOT EXISTS hh_clean_inbox AFTER DELETE ON offers BEGIN DELETE FROM inbox_receipts WHERE offer_id=OLD.id; END;"
          "CREATE TABLE IF NOT EXISTS measured_feedback(scope TEXT NOT NULL,source INTEGER NOT NULL,generation TEXT NOT NULL,family TEXT NOT NULL,"
          "target INTEGER NOT NULL,mode TEXT NOT NULL,samples INTEGER NOT NULL,eligible INTEGER NOT NULL,elapsed INTEGER NOT NULL,"
          "PRIMARY KEY(scope,source,generation,family,target,mode)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS selector_work_feedback(scope TEXT NOT NULL,source INTEGER NOT NULL,generation TEXT NOT NULL,"
          "family TEXT NOT NULL,target INTEGER NOT NULL,mode TEXT NOT NULL,samples INTEGER NOT NULL,"
          "relay_cpu_sec REAL NOT NULL,scoring_cpu_sec REAL NOT NULL,control_cpu_sec REAL NOT NULL,training_wall_sec REAL NOT NULL,"
          "relay_samples INTEGER NOT NULL,scoring_samples INTEGER NOT NULL,control_samples INTEGER NOT NULL,training_samples INTEGER NOT NULL,"
          "PRIMARY KEY(scope,source,generation,family,target,mode)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS selector_resource_feedback(scope TEXT NOT NULL,source INTEGER NOT NULL,generation TEXT NOT NULL,"
          "family TEXT NOT NULL,target INTEGER NOT NULL,mode TEXT NOT NULL,samples INTEGER NOT NULL,charged_seconds REAL NOT NULL,"
          "PRIMARY KEY(scope,source,generation,family,target,mode)) WITHOUT ROWID;"
          "CREATE TRIGGER IF NOT EXISTS hh_measured AFTER UPDATE OF finished ON attempts WHEN OLD.finished IS NULL AND "
          "NEW.finished IS NOT NULL AND NEW.outcome IN('evaluated','retained','trained','cached') BEGIN "
          "INSERT INTO measured_feedback SELECT NEW.scope,o.source,o.generation,(CASE WHEN o.archive='elite' THEN 'E:' ELSE 'F:' END)||o.family,"
          "NEW.target,NEW.mode,1,NEW.eligible,NEW.elapsed_cost_ns FROM offers o WHERE o.id=NEW.offer_id ON CONFLICT DO UPDATE SET "
          "samples=samples+1,eligible=eligible+excluded.eligible,elapsed=elapsed+excluded.elapsed; END;"
          "CREATE TABLE IF NOT EXISTS evidence.hh_events(sequence INTEGER PRIMARY KEY,scope TEXT NOT NULL,kind TEXT NOT NULL,"
          "id TEXT NOT NULL,at INTEGER NOT NULL,source INTEGER,target INTEGER,generation TEXT,offer_id TEXT,detail TEXT);"
          "CREATE INDEX IF NOT EXISTS evidence.hh_trace ON hh_events(scope,offer_id,sequence);"
          "CREATE TABLE IF NOT EXISTS evidence.discoveries(scope TEXT NOT NULL,strategy TEXT NOT NULL,offer_id TEXT NOT NULL,source INTEGER NOT NULL,at INTEGER NOT NULL,"
          "PRIMARY KEY(scope,strategy)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS evidence.local_carriers(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
          "native_id TEXT NOT NULL,attempt TEXT NOT NULL,depth INTEGER NOT NULL,weight REAL NOT NULL,PRIMARY KEY(scope,target,generation,native_id,attempt)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS evidence.local_credit(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
          "native_id TEXT NOT NULL,attempt TEXT NOT NULL,depth INTEGER NOT NULL,weight REAL NOT NULL,gain REAL NOT NULL,PRIMARY KEY(scope,target,generation,native_id,attempt)) WITHOUT ROWID;"
          "CREATE INDEX IF NOT EXISTS evidence.hh_event_offer ON hh_events(offer_id,sequence);"
          "CREATE INDEX IF NOT EXISTS evidence.hh_credit_attempt ON credit_paths(attempt_id);"
          "CREATE INDEX IF NOT EXISTS evidence.hh_local_credit_attempt ON local_credit(attempt);"
          "CREATE TABLE IF NOT EXISTS evidence.opportunities(cohort TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,epoch TEXT NOT NULL,"
          "first INTEGER NOT NULL,rows_count INTEGER NOT NULL,body TEXT NOT NULL,received INTEGER NOT NULL,"
          "PRIMARY KEY(cohort,target,generation,epoch,first)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS evidence.study_offers(id TEXT PRIMARY KEY,scope TEXT NOT NULL,generation TEXT NOT NULL) WITHOUT ROWID;"
          "CREATE VIEW IF NOT EXISTS evidence.offers AS SELECT * FROM study_offers;"
          "CREATE TABLE IF NOT EXISTS evidence.study_attempts(id TEXT PRIMARY KEY,scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
          "source INTEGER NOT NULL,offer_id TEXT NOT NULL,donor_id TEXT NOT NULL,mode TEXT NOT NULL,reserved INTEGER NOT NULL,finished INTEGER,"
          "candidate_id TEXT,outcome TEXT,elapsed_cost_ns INTEGER,fidelity TEXT) WITHOUT ROWID;"
          "CREATE INDEX IF NOT EXISTS evidence.by_generation ON study_attempts(generation,reserved);"
          "CREATE VIEW IF NOT EXISTS evidence.attempts AS SELECT * FROM study_attempts;"
          "CREATE TABLE IF NOT EXISTS evidence.retained_attempts AS SELECT a.*,CAST(NULL AS INTEGER) AS offered_at,"
          "CAST(NULL AS TEXT) AS source_generation,CAST(NULL AS TEXT) AS archive,"
          "CAST(NULL AS INTEGER) AS first_ack_at,CAST(NULL AS INTEGER) AS acknowledgments FROM main.attempts a WHERE 0;"
          "CREATE UNIQUE INDEX IF NOT EXISTS evidence.retained_attempt_id ON retained_attempts(id);"
          "CREATE INDEX IF NOT EXISTS evidence.retained_attempt_generation ON retained_attempts(generation,reserved,id);"
          "CREATE INDEX IF NOT EXISTS evidence.retained_attempt_offer ON retained_attempts(offer_id,target,generation);"
          "CREATE INDEX IF NOT EXISTS evidence.retained_attempt_donor ON retained_attempts(donor_id);"
          "CREATE INDEX IF NOT EXISTS evidence.retained_attempt_candidate ON retained_attempts(candidate_id) WHERE candidate_id IS NOT NULL;"
          "CREATE INDEX IF NOT EXISTS evidence.retained_attempt_expiry ON retained_attempts(finished);"
          "CREATE TABLE IF NOT EXISTS evidence.retained_retirement(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
          "first_reserved INTEGER NOT NULL,last_reserved INTEGER NOT NULL,attempts INTEGER NOT NULL,PRIMARY KEY(scope,target,generation)) WITHOUT ROWID;"
          "CREATE TRIGGER IF NOT EXISTS evidence.hh_retained_expiry AFTER DELETE ON retained_attempts BEGIN "
          "INSERT INTO retained_retirement VALUES(OLD.scope,OLD.target,OLD.generation,OLD.reserved,OLD.reserved,1) ON CONFLICT DO UPDATE SET "
          "first_reserved=min(first_reserved,excluded.first_reserved),last_reserved=max(last_reserved,excluded.last_reserved),attempts=attempts+1;END;"
          "CREATE TABLE IF NOT EXISTS evidence.runs(scope TEXT NOT NULL,engine INTEGER NOT NULL,generation TEXT NOT NULL,"
          "epoch TEXT NOT NULL,cohort TEXT NOT NULL,context TEXT NOT NULL,binary TEXT NOT NULL,label_profile TEXT NOT NULL,started INTEGER NOT NULL,"
          "PRIMARY KEY(scope,engine,generation,epoch)) WITHOUT ROWID;"
          "CREATE TABLE IF NOT EXISTS evidence.rejections(scope TEXT NOT NULL,target INTEGER NOT NULL,generation TEXT NOT NULL,"
          "attempt TEXT NOT NULL,digest TEXT NOT NULL,status INTEGER NOT NULL,body TEXT NOT NULL,at INTEGER NOT NULL,"
          "PRIMARY KEY(scope,target,generation,attempt,digest)) WITHOUT ROWID;",NULL,NULL,NULL)==SQLITE_OK &&
          sqlite3_exec(db,development_tables,NULL,NULL,NULL)==SQLITE_OK &&
          sqlite3_exec(db,lineage_tables,NULL,NULL,NULL)==SQLITE_OK && sqlite3_exec(db,"COMMIT",NULL,NULL,NULL)==SQLITE_OK;
    if(ok) ok=sqlite3_exec(db,"INSERT OR IGNORE INTO upgrades VALUES(4);",NULL,NULL,NULL)==SQLITE_OK;
    if(!ok) fprintf(stderr,"HH archive migration: %s\n",sqlite3_errmsg(db));
    sqlite3_close(db);return ok;
}
sqlite3 *hh_archive_open(bool operational)
{
    sqlite3 *db=open_db(SQLITE_OPEN_READWRITE|SQLITE_OPEN_URI);
    if (db && operational && sqlite3_exec(db,
        "ATTACH DATABASE 'file:mvgp-admission.sqlite?mode=ro' AS admission",
        NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return NULL;
    }
    if(db && (sqlite3_exec(db,"ATTACH DATABASE 'file:research.sqlite?mode=rw' AS evidence",NULL,NULL,NULL)!=SQLITE_OK || sqlite3_exec(db,
        "PRAGMA max_page_count=131072; PRAGMA evidence.synchronous=FULL; PRAGMA evidence.cache_size=-32768;"
        "CREATE TEMP TABLE retiring_offers(id TEXT PRIMARY KEY) WITHOUT ROWID;"
        "CREATE TEMP TABLE retiring_attempts(id TEXT PRIMARY KEY) WITHOUT ROWID;"
        "CREATE TEMP TABLE retirement_reason(reason TEXT NOT NULL);INSERT INTO retirement_reason VALUES('expired');"
        "CREATE TEMP TRIGGER observe_departure AFTER DELETE ON main.attempts BEGIN "
        "INSERT INTO retirement SELECT OLD.scope,OLD.target,OLD.generation,OLD.reserved,OLD.reserved,1 "
        "WHERE NOT EXISTS(SELECT 1 FROM retained_attempts WHERE id=OLD.id) ON CONFLICT DO UPDATE SET "
        "first_reserved=min(first_reserved,excluded.first_reserved),last_reserved=max(last_reserved,excluded.last_reserved),attempts=attempts+1;"
        "INSERT INTO late_children SELECT OLD.id,OLD.scope,OLD.target,OLD.generation,OLD.offer_id,OLD.donor_id,OLD.candidate_id,OLD.finished+3600 "
        "WHERE OLD.mode IN('component','variation') AND OLD.candidate_id IS NOT NULL AND OLD.finished>CAST(strftime('%s','now') AS INTEGER)-3600;END;"
        "CREATE TEMP TRIGGER settle_expired_family_work AFTER UPDATE OF finished ON main.attempts "
        "WHEN OLD.finished IS NULL AND NEW.outcome='expired' AND NEW.forecast IS NOT NULL AND EXISTS(SELECT 1 FROM family_work_receipts "
        "WHERE attempt_id=NEW.id AND phase='reservation-v2') BEGIN "
        "INSERT INTO family_work_receipts VALUES(NEW.id,'expiry',NEW.finished,NEW.scope,NEW.target,NEW.generation,NEW.family,NEW.mode,"
        "NEW.forecast,NULL,NULL,NULL,NULL,NULL,NEW.forecast,'expired');"
        "UPDATE family_work SET charged=charged+max(0,coalesce((SELECT sum(relay_cpu_ns) FROM family_work_receipts "
        "WHERE attempt_id=NEW.id AND phase IN('reservation-v2','renewal-v2')),0)-NEW.forecast) "
        "WHERE scope=NEW.scope AND target=NEW.target AND family=NEW.family AND mode=NEW.mode; END;"
        "CREATE TEMP TRIGGER observe_offer AFTER INSERT ON main.offers WHEN EXISTS(SELECT 1 FROM study_scopes WHERE scope=NEW.scope) BEGIN "
        "INSERT INTO hh_events(scope,kind,id,at,source,generation,offer_id,detail) VALUES(NEW.scope,'offered',NEW.id,NEW.created,NEW.source,NEW.generation,NEW.id,NEW.body);"
        "INSERT OR IGNORE INTO study_offers VALUES(NEW.id,NEW.scope,NEW.generation);"
        "INSERT OR IGNORE INTO discoveries VALUES(NEW.scope,NEW.strategy_id,NEW.id,NEW.source,NEW.created);END;"
        "CREATE TEMP TRIGGER observe_retirement AFTER UPDATE OF active ON main.offers WHEN OLD.active=1 AND NEW.active=0 "
        "AND EXISTS(SELECT 1 FROM study_scopes WHERE scope=NEW.scope) BEGIN INSERT INTO hh_events(scope,kind,id,at,source,generation,offer_id,detail) "
        "VALUES(NEW.scope,'retired',NEW.id,strftime('%s','now'),NEW.source,NEW.generation,NEW.id,(SELECT reason FROM retirement_reason));END;"
        "CREATE TEMP TRIGGER observe_reservation AFTER INSERT ON main.attempts WHEN EXISTS(SELECT 1 FROM study_scopes WHERE scope=NEW.scope) BEGIN "
        "INSERT INTO hh_events(scope,kind,id,at,source,target,generation,offer_id,detail) VALUES(NEW.scope,'reserved',NEW.id,NEW.reserved,NEW.source,NEW.target,NEW.generation,NEW.offer_id,NEW.reservation);"
        "INSERT OR IGNORE INTO study_attempts(id,scope,target,generation,source,offer_id,donor_id,mode,reserved) VALUES(NEW.id,NEW.scope,NEW.target,NEW.generation,NEW.source,NEW.offer_id,NEW.donor_id,NEW.mode,NEW.reserved);END;"
        "CREATE TEMP TRIGGER observe_finish AFTER UPDATE OF finished ON main.attempts WHEN OLD.finished IS NULL AND NEW.finished IS NOT NULL "
        "AND EXISTS(SELECT 1 FROM study_scopes WHERE scope=NEW.scope) BEGIN INSERT INTO hh_events(scope,kind,id,at,source,target,generation,offer_id,detail) "
        "VALUES(NEW.scope,NEW.outcome,NEW.id,NEW.finished,NEW.source,NEW.target,NEW.generation,NEW.offer_id,NEW.body);"
        "UPDATE study_attempts SET finished=NEW.finished,candidate_id=NEW.candidate_id,outcome=NEW.outcome,elapsed_cost_ns=NEW.elapsed_cost_ns,fidelity=NEW.fidelity WHERE id=NEW.id; END;"
        "CREATE TEMP TRIGGER observe_ack AFTER INSERT ON main.inbox_receipts BEGIN INSERT INTO hh_events(scope,kind,id,at,source,target,generation,offer_id,detail) "
        "SELECT o.scope,'received',NEW.inbox,NEW.at,o.source,NEW.target,NEW.generation,NEW.offer_id,NEW.delivery FROM offers o "
        "JOIN study_scopes s ON s.scope=o.scope WHERE o.id=NEW.offer_id; END;",NULL,NULL,NULL)!=SQLITE_OK)) {
        sqlite3_close(db);return NULL;
    }
    return db;
}

sqlite3 *hh_archive_open_live(bool prepare)
{
    sqlite3 *db=NULL;
    const char *attach=prepare ? "ATTACH DATABASE 'live-development.sqlite' AS evidence;"
        : "ATTACH DATABASE 'file:live-development.sqlite?mode=rw' AS evidence;";
    if(sqlite3_open_v2(":memory:",&db,SQLITE_OPEN_READWRITE|SQLITE_OPEN_CREATE|SQLITE_OPEN_URI,NULL)==SQLITE_OK &&
       sqlite3_exec(db,attach,NULL,NULL,NULL)==SQLITE_OK && sqlite3_exec(db,
        "PRAGMA temp_store=MEMORY; PRAGMA evidence.page_size=4096; PRAGMA evidence.journal_mode=WAL;"
        "PRAGMA evidence.synchronous=OFF; PRAGMA evidence.cache_size=-16384; PRAGMA evidence.journal_size_limit=16777216;",
        NULL,NULL,NULL)==SQLITE_OK &&
       (!prepare || (sqlite3_exec(db,"BEGIN IMMEDIATE;",NULL,NULL,NULL)==SQLITE_OK &&
         sqlite3_exec(db,development_tables,NULL,NULL,NULL)==SQLITE_OK &&
         sqlite3_exec(db,live_development_tables,NULL,NULL,NULL)==SQLITE_OK &&
         sqlite3_exec(db,"COMMIT",NULL,NULL,NULL)==SQLITE_OK))) {
        char limit[64];
        snprintf(limit,sizeof limit,"PRAGMA evidence.max_page_count=%d",HH_LIVE_DEVELOPMENT_MAX_PAGES);
        if(sqlite3_exec(db,limit,NULL,NULL,NULL)==SQLITE_OK) return db;
    }
    if(db) fprintf(stderr,"HH live development: %s\n",sqlite3_errmsg(db));
    sqlite3_close(db);
    return NULL;
}
static bool bind_statement(sqlite3_stmt *q,const char *types,va_list args)
{
    int rc=SQLITE_OK;
    for(int i=0;types[i] && rc==SQLITE_OK;i++) {
        if(types[i]=='s') {
            const char *s=va_arg(args,const char *);
            rc=s?sqlite3_bind_text(q,i+1,s,-1,SQLITE_TRANSIENT):sqlite3_bind_null(q,i+1);
        } else if(types[i]=='b') {
            const void *bytes=va_arg(args,const void *);
            const int length=va_arg(args,int);
            rc=sqlite3_bind_blob(q,i+1,bytes,length,SQLITE_TRANSIENT);
        } else if(types[i]=='i') rc=sqlite3_bind_int(q,i+1,va_arg(args,int));
        else if(types[i]=='d') rc=sqlite3_bind_double(q,i+1,va_arg(args,double));
        else if(types[i]=='l') rc=sqlite3_bind_int64(q,i+1,va_arg(args,int64_t));
        else rc=SQLITE_MISUSE;
    }
    return rc==SQLITE_OK && sqlite3_bind_parameter_count(q)==(int)strlen(types);
}
static sqlite3_stmt *statement(sqlite3 *db,const char *query,const char *types,...)
{
    sqlite3_stmt *q=NULL;
    if(sqlite3_prepare_v2(db,query,-1,&q,NULL)!=SQLITE_OK) return NULL;
    va_list args;va_start(args,types);
    bool ok=bind_statement(q,types,args);
    va_end(args);
    if(ok) return q;
    sqlite3_finalize(q);return NULL;
}
static bool insert_row(sqlite3_stmt *q,const char *types,...)
{
    va_list args;va_start(args,types);
    bool ok=bind_statement(q,types,args);
    va_end(args);
    if(ok) ok=sqlite3_step(q)==SQLITE_DONE;
    sqlite3_reset(q);
    return ok;
}
static const char live_development_receipt_sql[]=
    "INSERT INTO evidence.live_development_receipts VALUES(?,?,?,?,?,?) ON CONFLICT DO UPDATE SET "
    "start=excluded.start,end=excluded.end,digest=excluded.digest";

static bool apply(sqlite3_stmt *q)
{
    bool ok=q && sqlite3_step(q)==SQLITE_DONE;
    sqlite3_finalize(q);return ok;
}
sqlite3 *hh_archive_open_admission(bool prepare)
{
    sqlite3 *db = NULL;
    int flags = SQLITE_OPEN_READWRITE | (prepare ? SQLITE_OPEN_CREATE : 0);
    if (sqlite3_open_v2("mvgp-admission.sqlite", &db, flags, NULL) == SQLITE_OK &&
        sqlite3_busy_timeout(db, 100) == SQLITE_OK &&
        sqlite3_exec(db, "PRAGMA synchronous=FULL", NULL, NULL, NULL) == SQLITE_OK &&
        (!prepare || sqlite3_exec(db,
            "PRAGMA journal_mode=WAL;"
            "CREATE TABLE IF NOT EXISTS admissions(generation TEXT NOT NULL,context BLOB NOT NULL,"
            "fingerprint BLOB NOT NULL,owner INTEGER NOT NULL,lease BLOB NOT NULL,expires INTEGER NOT NULL,"
            "finished INTEGER NOT NULL,PRIMARY KEY(generation,context,fingerprint)) WITHOUT ROWID;"
            "CREATE INDEX IF NOT EXISTS admissions_expiry ON admissions(expires) WHERE finished=0;"
            "CREATE INDEX IF NOT EXISTS admissions_lease ON admissions(owner,lease,generation,context);",
            NULL, NULL, NULL) == SQLITE_OK)) return db;
    if (db) sqlite3_close(db);
    return NULL;
}

static bool admission_digest(const unsigned char text[64], unsigned char bytes[32])
{
    for (size_t i = 0; i < 32; i++) {
        unsigned char hi = text[2 * i], lo = text[2 * i + 1];
        if (hi >= '0' && hi <= '9') hi -= '0';
        else if (hi >= 'a' && hi <= 'f') hi = (unsigned char)(hi - 'a' + 10);
        else return false;
        if (lo >= '0' && lo <= '9') lo -= '0';
        else if (lo >= 'a' && lo <= 'f') lo = (unsigned char)(lo - 'a' + 10);
        else return false;
        bytes[i] = (unsigned char)(hi * 16 + lo);
    }
    return true;
}

static int fleet_admission_state(sqlite3 *db, const HhPeer *peer, const char *strategy, int owner)
{
    unsigned char context[32], fingerprint[32];
    if (strlen(strategy) != 64 || !admission_digest((const unsigned char *)strategy, fingerprint) ||
        !admission_digest((const unsigned char *)peer->context, context)) return 0;
    sqlite3_stmt *row = statement(db,
        "SELECT finished,expires FROM admission.admissions WHERE generation=? AND context=? AND fingerprint=? AND owner=?",
        "sbbi", peer->generation, (const void *)context, 32, (const void *)fingerprint, 32, owner);
    const int found = row ? sqlite3_step(row) : SQLITE_ERROR;
    int state = -1;
    if (found == SQLITE_DONE) state = 0;
    else if (found == SQLITE_ROW)
        state = sqlite3_column_int(row, 0) ? 1 : sqlite3_column_int64(row, 1) > time(NULL) ? 2 : 0;
    sqlite3_finalize(row);
    return state;
}

int hh_archive_admissions(sqlite3 *db, unsigned worker, const char *generation, const char *context,
                          unsigned operation, const unsigned char nonce[HH_ADMISSION_NONCE],
                          const unsigned char *entries, const unsigned char *ordinals, size_t count,
                          unsigned char *decisions)
{
    unsigned char context_bytes[32], lease[32] = {0};
    if (!db || !count || count > MVHH_BATCH_SIZE || worker < HH_MVGP_FIRST || worker >= HH_WORKERS ||
        operation < HH_WIRE_RESERVE || operation > HH_WIRE_COMPLETE ||
        !admission_digest((const unsigned char *)context, context_bytes)) return 422;
    memcpy(lease, nonce, HH_ADMISSION_NONCE);
    const bool reserve = operation == HH_WIRE_RESERVE;
    const int64_t now = time(NULL);
    const int64_t expires = now + MVHH_LEASE_SECONDS;
    if (now < 0 || sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) return 503;

    const char *lookup_sql = reserve
        ? "SELECT owner,lease,expires,finished FROM admissions WHERE generation=? AND context=? AND fingerprint=?"
        : "SELECT owner,lease,expires,finished FROM admissions WHERE generation=? AND context=? AND lease=? AND owner=?";
    const char *change_sql = reserve
        ? "INSERT INTO admissions SELECT ?1,?2,?3,?4,?5,?6,0 "
          "WHERE NOT EXISTS(SELECT 1 FROM admissions WHERE generation=?1 AND context=?2 AND owner=?4 AND lease=?5 AND fingerprint<>?3) "
          "ON CONFLICT(generation,context,fingerprint) DO UPDATE SET "
          "owner=excluded.owner,lease=excluded.lease,expires=excluded.expires"
        : operation == HH_WIRE_RENEW
            ? "UPDATE admissions SET expires=?5 WHERE generation=?1 AND context=?2 AND owner=?3 AND lease=?4"
            : "UPDATE admissions SET finished=?5,expires=0 WHERE generation=?1 AND context=?2 AND owner=?3 AND lease=?4";
    sqlite3_stmt *lookup = NULL, *change = NULL;
    bool ok = sqlite3_prepare_v2(db, lookup_sql, -1, &lookup, NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(db, change_sql, -1, &change, NULL) == SQLITE_OK &&
        sqlite3_bind_text(lookup, 1, generation, -1, SQLITE_STATIC) == SQLITE_OK &&
        sqlite3_bind_blob(lookup, 2, context_bytes, sizeof context_bytes, SQLITE_STATIC) == SQLITE_OK;
    if (ok && !reserve) ok = sqlite3_bind_int(lookup, 4, (int)worker) == SQLITE_OK;
    if (ok && reserve) ok = apply(statement(db,
        "DELETE FROM admissions WHERE (generation,context,fingerprint) IN (SELECT generation,context,fingerprint "
        "FROM admissions WHERE finished=0 AND expires<=? ORDER BY expires LIMIT ?)", "li", now, MVHH_BATCH_SIZE));

    for (size_t i = 0; ok && i < count; i++) {
        const unsigned char ordinal = ordinals[i];
        lease[HH_ADMISSION_NONCE] = ordinal;
        const void *fingerprint = reserve ? entries + ordinal * HH_ADMISSION_FINGERPRINT : NULL;
        const int bound = sqlite3_bind_blob(lookup, 3, reserve ? fingerprint : (const void *)lease,
            reserve ? HH_ADMISSION_FINGERPRINT : (int)sizeof lease, SQLITE_TRANSIENT);
        const int found = bound == SQLITE_OK ? sqlite3_step(lookup) : SQLITE_ERROR;
        const bool done = found == SQLITE_ROW && sqlite3_column_int(lookup, 3);
        const bool active = found == SQLITE_ROW && sqlite3_column_int64(lookup, 2) > now;
        const bool holder = found == SQLITE_ROW && (!reserve || (sqlite3_column_int(lookup, 0) == (int)worker &&
            sqlite3_column_bytes(lookup, 1) == (int)sizeof lease &&
            !CRYPTO_memcmp(sqlite3_column_blob(lookup, 1), lease, sizeof lease)));
        const bool unique = reserve || found != SQLITE_ROW || sqlite3_step(lookup) == SQLITE_DONE;
        sqlite3_reset(lookup);
        decisions[i] = MVHH_BUSY;
        if (!unique || (found != SQLITE_ROW && found != SQLITE_DONE)) {
            ok = false;
        } else if (done) {
            decisions[i] = operation == HH_WIRE_COMPLETE && holder ? MVHH_GRANTED : MVHH_COMPLETE;
        } else if (reserve && (!active || holder)) {
            ok = insert_row(change, "sbbibl", generation, (const void *)context_bytes, (int)sizeof context_bytes,
                fingerprint, HH_ADMISSION_FINGERPRINT, (int)worker, (const void *)lease, (int)sizeof lease, expires);
            if (ok && sqlite3_changes(db) == 1) decisions[i] = MVHH_GRANTED;
        } else if (active && holder) {
            const int64_t value = operation == HH_WIRE_RENEW ? expires : 1;
            ok = insert_row(change, "sbibl", generation, (const void *)context_bytes, (int)sizeof context_bytes,
                (int)worker, (const void *)lease, (int)sizeof lease, value);
            if (ok && sqlite3_changes(db) == 1) decisions[i] = MVHH_GRANTED;
        }
    }
    sqlite3_finalize(change);
    sqlite3_finalize(lookup);
    if (ok && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) return 200;
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    return 503;
}

static int scalar(sqlite3_stmt *q)
{
    int n=q && sqlite3_step(q)==SQLITE_ROW?sqlite3_column_int(q,0):-1;
    sqlite3_finalize(q);return n;
}
static int64_t amount(sqlite3_stmt *q)
{
    int64_t n=q && sqlite3_step(q)==SQLITE_ROW?sqlite3_column_int64(q,0):-1;
    sqlite3_finalize(q);return n;
}
static int64_t live_bytes(sqlite3 *db)
{
    int pages=scalar(statement(db,"PRAGMA page_count",""));
    int free_pages=scalar(statement(db,"PRAGMA freelist_count",""));
    int page_size=scalar(statement(db,"PRAGMA page_size",""));
    return pages>=free_pages && free_pages>=0 && page_size>0?(int64_t)(pages-free_pages)*page_size:INT64_MAX;
}
static bool retire_batch(sqlite3 *db,int64_t now,bool pressure)
{
    if(sqlite3_exec(db,"BEGIN IMMEDIATE",NULL,NULL,NULL)!=SQLITE_OK) return false;
    bool ok=apply(statement(db,"DELETE FROM retiring_offers","")) &&
        apply(statement(db,"INSERT INTO retiring_offers SELECT o.id FROM offers o LEFT JOIN components c ON c.offer_id=o.id "
            "WHERE ((? AND o.active=0 AND o.created<? AND c.offer_id IS NULL) OR o.created<?) "
            "AND NOT EXISTS(SELECT 1 FROM attempts a WHERE a.offer_id=o.id AND a.finished IS NULL) "
            "ORDER BY o.created LIMIT 128","ill",pressure,now-60,now-2*86400)) &&
        apply(statement(db,"DELETE FROM retiring_attempts","")) &&
        apply(statement(db,"INSERT INTO retiring_attempts SELECT a.id FROM attempts a LEFT JOIN offers o ON o.id=a.offer_id "
            "WHERE a.finished IS NOT NULL AND (a.offer_id IN(SELECT id FROM retiring_offers) OR "
            "(o.id IS NULL AND a.reserved<?) OR (? AND a.finished<? AND a.budget IS NOT NULL)) "
            "ORDER BY a.reserved LIMIT 256","lil",now-2*86400,pressure,now-HH_LEASE_SECONDS)) &&
        apply(statement(db,"INSERT OR IGNORE INTO evidence.retained_attempts SELECT a.*,o.created,o.generation,o.archive,"
            "(SELECT min(r.at) FROM inbox_receipts r WHERE r.offer_id=a.offer_id AND r.target=a.target AND r.generation=a.generation),"
            "(SELECT nullif(count(*),0) FROM inbox_receipts r WHERE r.offer_id=a.offer_id AND r.target=a.target AND r.generation=a.generation) "
            "FROM retiring_attempts pick JOIN attempts a ON a.id=pick.id LEFT JOIN offers o ON o.id=a.offer_id",""));
    if(!ok || sqlite3_exec(db,"COMMIT",NULL,NULL,NULL)!=SQLITE_OK) {
        sqlite3_exec(db,"ROLLBACK",NULL,NULL,NULL);
        return false;
    }

    if(sqlite3_exec(db,"BEGIN IMMEDIATE",NULL,NULL,NULL)!=SQLITE_OK) return false;
    ok=apply(statement(db,"DELETE FROM attempts WHERE id IN(SELECT id FROM retiring_attempts) AND EXISTS("
            "SELECT 1 FROM evidence.retained_attempts r WHERE r.id=attempts.id AND r.finished=attempts.finished "
            "AND r.outcome_digest IS attempts.outcome_digest AND r.body IS attempts.body AND r.reservation IS attempts.reservation)","")) &&
        apply(statement(db,"DELETE FROM offers WHERE id IN(SELECT id FROM retiring_offers) "
            "AND NOT EXISTS(SELECT 1 FROM attempts a WHERE a.offer_id=offers.id)",""));
    if(ok && sqlite3_exec(db,"COMMIT",NULL,NULL,NULL)==SQLITE_OK) return true;
    sqlite3_exec(db,"ROLLBACK",NULL,NULL,NULL);
    return false;
}
static bool writer_room(sqlite3 *db)
{
    static int64_t last=0;
    static bool available=true,rotating=false;
    int64_t now=time(NULL);
    if(now==last) return available;
    last=now;
    int64_t bytes=live_bytes(db);
    if(bytes>384LL*1024*1024) rotating=true;
    if(bytes<=320LL*1024*1024) rotating=false;
    if(rotating && bytes!=INT64_MAX && retire_batch(db,now,true)) bytes=live_bytes(db);
    available=bytes<480LL*1024*1024;
    return available;
}
static json_object *get(const json_object *o,const char *k)
{
    json_object *v=NULL;
    return o && json_object_object_get_ex(o,k,&v)?v:NULL;
}
static const char *str(const json_object *o,const char *k)
{
    json_object *v=get(o,k);
    if(!json_object_is_type(v,json_type_string)) return "";
    const char *s=json_object_get_string(v);
    return strlen(s)==(size_t)json_object_get_string_len(v)?s:"";
}
static bool hex(const char *s,size_t size)
{
    return strlen(s)==size && strspn(s,"0123456789abcdef")==size;
}
static int known(const char *s,const char *const *list,size_t count)
{
    for(size_t i=0;i<count;i++) if(!strcmp(s,list[i])) return (int)i;
    return -1;
}
static bool keys(json_object *obj,const char *allowed)
{
    if(!json_object_is_type(obj,json_type_object)) return false;
    json_object_object_foreach(obj,k,v) {
        (void)v;
        size_t len=strlen(k);
        if(!len || len>40 || strspn(k,"abcdefghijklmnopqrstuvwxyz_0123456789")!=len) return false;
        const char *field=strstr(allowed,k);
        while(field && (field==allowed || field[-1]!=' ' || field[len]!=' ')) field=strstr(field+1,k);
        if(!field) return false;
    }
    return true;
}
static bool number(json_object *v)
{
    return (json_object_is_type(v,json_type_double) || json_object_is_type(v,json_type_int)) && isfinite(json_object_get_double(v));
}
static bool positive_integer(json_object *v)
{
    return json_object_is_type(v,json_type_int) && json_object_get_int64(v)>=0;
}
static bool uuid(const char *s)
{
    if(strlen(s)!=36) return false;
    for(unsigned i=0;i<36;i++)
        if((i==8||i==13||i==18||i==23)?s[i]!='-':!strchr("0123456789abcdef",s[i])) return false;
    return true;
}
static bool valid_development(const HhPeer *p,json_object *d,bool point)
{
    if(!keys(d," schema parent_strategy_id parent_offer_id attempt_id label_profile ledger_sha256 observed_from observed_until years drawdown_pct trades measured_years target_years complete scoring_cpu_ns control_cpu_ns training_share_wall_ns training_host_cpu_ns training_gpu_stream_ns gross_cents commission_cents runtime_ns profit_deficit_ppm trade_deficit_ppm drawdown_excess_ppm ") ||
       strcmp(str(d,"schema"),"hh-development/2") || !positive_integer(get(d,"measured_years")) || !positive_integer(get(d,"target_years")) ||
       json_object_get_int64(get(d,"target_years"))!=p->count || !json_object_is_type(get(d,"complete"),json_type_boolean)) return false;
    if(get(d,"gross_cents") || get(d,"commission_cents")) {
        if(!json_object_is_type(get(d,"gross_cents"),json_type_int) || !json_object_is_type(get(d,"commission_cents"),json_type_int) ||
           json_object_get_int64(get(d,"commission_cents"))<0) return false;
    }
    if(get(d,"label_profile") && !hex(str(d,"label_profile"),64)) return false;
    if(get(d,"ledger_sha256") && !hex(str(d,"ledger_sha256"),64)) return false;
    json_object *years=get(d,"years");
    if(!json_object_is_type(years,json_type_array)) return false;
    size_t n=json_object_array_length(years);
    if(n>(size_t)p->count || (int64_t)n!=json_object_get_int64(get(d,"measured_years")) ||
       (json_object_get_boolean(get(d,"complete")) && n!=(size_t)p->count)) return false;
    const char *const ints[]={"scoring_cpu_ns","control_cpu_ns","training_share_wall_ns","training_host_cpu_ns",
        "training_gpu_stream_ns","runtime_ns","trades","profit_deficit_ppm","trade_deficit_ppm","drawdown_excess_ppm"};
    for(size_t i=0;i<sizeof ints/sizeof *ints;i++) {
        json_object *value=get(d,ints[i]);
        if(value && (!positive_integer(value) || json_object_get_uint64(value)>INT64_MAX)) return false;
    }
    json_object *dd=get(d,"drawdown_pct");
    if(dd && (!number(dd) || json_object_get_double(dd)<0)) return false;
    if(get(d,"observed_from") || get(d,"observed_until")) {
        if(!positive_integer(get(d,"observed_from")) || !positive_integer(get(d,"observed_until"))) return false;
        int64_t from=json_object_get_int64(get(d,"observed_from")),until=json_object_get_int64(get(d,"observed_until"));
        if(from>until || (from==until && (!point || n || !dd)) || from<p->from || until>p->until) return false;
    }
    uint32_t mask=0;
    for(size_t i=0;i<n;i++) {
        json_object *row=json_object_array_get_idx(years,i);int y=0;
        if(!keys(row," year net_cents trades drawdown_pct ") || !positive_integer(get(row,"year"))) return false;
        int64_t year=json_object_get_int64(get(row,"year"));
        while(y<p->count && p->years[y]!=year) y++;
        if(y==p->count || (mask & (UINT32_C(1)<<y))) return false;
        mask|=UINT32_C(1)<<y;
        if(get(row,"net_cents") && !json_object_is_type(get(row,"net_cents"),json_type_int)) return false;
        if(get(row,"trades") && !positive_integer(get(row,"trades"))) return false;
        if(get(row,"drawdown_pct") && (!number(get(row,"drawdown_pct")) || json_object_get_double(get(row,"drawdown_pct"))<0)) return false;
    }
    return true;
}
static const char *fidelity(json_object *a,json_object *b,bool annual_drawdown)
{
    if(!a || !b || !get(a,"observed_from") || !get(b,"observed_from") ||
       json_object_get_int64(get(a,"observed_from"))!=json_object_get_int64(get(b,"observed_from")) ||
       json_object_get_int64(get(a,"observed_until"))!=json_object_get_int64(get(b,"observed_until")) || !json_object_get_boolean(get(a,"complete")) || !json_object_get_boolean(get(b,"complete")) ||
       !get(a,"drawdown_pct") || !get(b,"drawdown_pct")) return "uncomparable";
    bool different=fabs(json_object_get_double(get(a,"drawdown_pct"))-json_object_get_double(get(b,"drawdown_pct")))>1e-8;
    json_object *left=get(a,"years"),*right=get(b,"years");
    size_t n=json_object_array_length(left);bool partial=!get(a,"ledger_sha256") || !get(b,"ledger_sha256");
    if(!partial && strcmp(str(a,"ledger_sha256"),str(b,"ledger_sha256"))) different=true;
    if(!n || n!=json_object_array_length(right)) return "uncomparable";
    for(size_t i=0;i<n;i++) {
        json_object *x=json_object_array_get_idx(left,i),*y=NULL;
        for(size_t j=0;j<n;j++) {
            json_object *row=json_object_array_get_idx(right,j);
            if(json_object_get_int(get(x,"year"))==json_object_get_int(get(row,"year"))) {y=row;break;}
        }
        if(!y) return "uncomparable";
        const char *const required[]={"net_cents","trades"};
        for(size_t j=0;j<2;j++) {
            if(!get(x,required[j]) || !get(y,required[j])) partial=true;
            else if(json_object_get_int64(get(x,required[j]))!=json_object_get_int64(get(y,required[j]))) different=true;
        }
        if(!annual_drawdown) continue;
        if(!get(x,"drawdown_pct") || !get(y,"drawdown_pct")) partial=true;
        else if(get(x,"drawdown_pct") && fabs(json_object_get_double(get(x,"drawdown_pct"))-json_object_get_double(get(y,"drawdown_pct")))>1e-8) different=true;
    }
    return different?"diverged":partial?"uncomparable":"matched";
}
static json_object *parse_offer(const char *text)
{
    json_tokener *parser=json_tokener_new_ex(128);
    if(!parser) return NULL;
    json_object *o=json_tokener_parse_ex(parser,text,(int)strlen(text));
    if(json_tokener_get_error(parser)!=json_tokener_success) {json_object_put(o);o=NULL;}
    json_tokener_free(parser);return o;
}
static bool expression_allowed(json_object *expr)
{
    if(number(expr)) return true;
    if(!keys(expr," feature value op args ")) return false;
    if(get(expr,"feature")) return json_object_object_length(expr)==1 && *str(expr,"feature");
    if(get(expr,"value")) return json_object_object_length(expr)==1 && number(get(expr,"value"));
    json_object *args=get(expr,"args");
    if(!*str(expr,"op") || !json_object_is_type(args,json_type_array) || json_object_object_length(expr)!=2) return false;
    for(size_t i=0;i<json_object_array_length(args);i++) if(!expression_allowed(json_object_array_get_idx(args,i))) return false;
    return true;
}
static bool allowed_descriptor(json_object *desc)
{
    if(!keys(desc," direction entry exit filter stop target risk_bp ")) return false;
    const char *const roles[]={"entry","exit"};
    for(size_t i=0;i<2;i++) {
        json_object *r=get(desc,roles[i]),*signal=get(r,"signal");
        if(!keys(r," kind reference signal period fast slow level bars ")) return false;
        json_object_object_foreach(r,key,v) {
            if(strcmp(key,"kind") && strcmp(key,"reference") && strcmp(key,"signal") && !number(v)) return false;
        }
        if(get(r,"reference") && !*str(r,"reference")) return false;
        if(signal && (!keys(signal," expression formula threshold weight ") || !expression_allowed(get(signal,"expression")) ||
            !number(get(signal,"threshold")) || !number(get(signal,"weight")) || (get(signal,"formula") && !*str(signal,"formula")))) return false;
    }
    json_object *stop=get(desc,"stop"),*target=get(desc,"target"),*filter=get(desc,"filter");
    return (!stop || (keys(stop," period multiple ") && number(get(stop,"period")) && number(get(stop,"multiple")))) &&
        (!target || (keys(target," multiple ") && number(get(target,"multiple")))) &&
        (!filter || (keys(filter," kind period ") && *str(filter,"kind") && number(get(filter,"period")))) &&
        (!get(desc,"risk_bp") || number(get(desc,"risk_bp")));
}
static bool matches_executable(json_object *program, const char *strategy)
{
    if(!keys(program," labp_hex risk ")) return false;
    const char *bytes=str(program,"labp_hex");size_t size=strlen(bytes);
    if(size<2 || size>2*262144u || (size%2) || !hex(bytes,size)) return false;
    json_object *risk=get(program,"risk");
    if(!json_object_is_type(risk,json_type_array) || json_object_array_length(risk)!=7) return false;
    double values[7];
    for(size_t i=0;i<7;i++) {
        json_object *value=json_object_array_get_idx(risk,i);
        if(!number(value) || (values[i]=json_object_get_double(value))<0) return false;
    }
    unsigned char *program_bytes=malloc(size/2);
    if(!program_bytes) return false;
    for(size_t i=0;i<size;i+=2) {
        unsigned char high=bytes[i]<='9'?bytes[i]-'0':bytes[i]-'a'+10;
        unsigned char low=bytes[i+1]<='9'?bytes[i+1]-'0':bytes[i+1]-'a'+10;
        program_bytes[i/2]=(unsigned char)(high*16+low);
    }
    char verified[65];
    bool same=mgen_executable_key(program_bytes,size/2,values,verified) && !strcmp(verified,strategy);
    free(program_bytes);
    return same;
}
static bool matches_id(const HhPeer *p,unsigned source,json_object *offer)
{
    char key[320],id[65]; unsigned char digest[SHA256_DIGEST_LENGTH];
    snprintf(key,sizeof key,"hh-offer/2:%s:%s:%s:%s:%c",p->generation,p->scope,hh_worker_name(source),str(offer,"strategy_id"),
             !strcmp(str(offer,"archive"),"elite")?'E':'F');
    SHA256((unsigned char *)key,strlen(key),digest);
    for(size_t i=0;i<sizeof digest;i++) snprintf(id+i*2,3,"%02x",digest[i]);
    return !strcmp(id,str(offer,"offer_id"));
}
static int cmp_name(const void *a,const void *b)
{
    return strcmp(*(const char *const *)a,*(const char *const *)b);
}
static json_object *sorted_rule(json_object *value)
{
    if(json_object_is_type(value,json_type_array)) {
        json_object *copy=json_object_new_array();
        if(copy) for(size_t i=0;i<json_object_array_length(value);i++) json_object_array_add(copy,sorted_rule(json_object_array_get_idx(value,i)));
        return copy;
    }
    if(!json_object_is_type(value,json_type_object)) return json_object_get(value);
    size_t count=json_object_object_length(value),i=0;
    const char **names=calloc(count?count:1,sizeof *names);json_object *copy=json_object_new_object();
    if(!names || !copy) {free(names);json_object_put(copy);return NULL;}
    json_object_object_foreach(value,key,item) {(void)item;names[i++]=key;}
    qsort(names,count,sizeof *names,cmp_name);
    for(i=0;i<count;i++) json_object_object_add(copy,names[i],sorted_rule(get(value,names[i])));
    free(names);return copy;
}
static bool component_role_valid(const char *role)
{
    if(!strcmp(role,"entry") || !strcmp(role,"exit")) return true;
    const char *p=strchr(role,':');
    return p && (!strncmp(role,"entry:",6) || !strncmp(role,"exit:",5)) &&
        p[1] && strlen(role)<54 && strspn(p+1,"01")==strlen(p+1);
}
static json_object *component_value(const json_object *offer,const char *role)
{
    if(!component_role_valid(role)) return NULL;
    const char *path=strchr(role,':');
    if(!path) return get(get(offer,"strategy"),role);
    json_object *rule=get(get(offer,"strategy"),role[1]=='n'?"entry":"exit");
    json_object *node=get(get(rule,"signal"),"expression");
    for(path++;*path && node;path++) {
        json_object *args=get(node,"args");
        if(!json_object_is_type(args,json_type_array)) return NULL;
        node=json_object_array_get_idx(args,(size_t)(*path-'0'));
    }
    return json_object_is_type(node,json_type_object)?node:NULL;
}
static bool component_key(const HhPeer *p,const json_object *offer,const char *role,char id[65])
{
    json_object *rule=component_value(offer,role);
    if(!rule) return false;
    json_object *typed=json_object_new_array();
    if(!typed) return false;
    json_object_array_add(typed,json_object_new_string("hh-component/2"));
    json_object_array_add(typed,json_object_new_string(p->context));json_object_array_add(typed,json_object_new_string(role));
    json_object *copy=sorted_rule(rule);
    if(!copy) {json_object_put(typed);return false;}
    json_object_array_add(typed,copy);
    const char *body=json_object_to_json_string_ext(typed,JSON_C_TO_STRING_PLAIN);
    unsigned char bytes[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char *)body,strlen(body),bytes);
    for(size_t i=0;i<sizeof bytes;i++) snprintf(id+2*i,3,"%02x",bytes[i]);
    json_object_put(typed);
    return true;
}
static json_object *operator_shape(json_object *value)
{
    if(number(value)) return json_object_new_string(json_object_is_type(value,json_type_int)?"<integer>":"<real>");
    if(json_object_is_type(value,json_type_object)) {
        json_object *result=json_object_new_object();
        if(!result) return NULL;
        json_object_object_foreach(value,key,child) {
            if(!strcmp(key,"formula")) continue;
            json_object *shape=operator_shape(child);
            if(child && !shape) {json_object_put(result);return NULL;}
            json_object_object_add(result,key,shape);
        }
        return result;
    }
    if(json_object_is_type(value,json_type_array)) {
        json_object *result=json_object_new_array();
        if(!result) return NULL;
        for(size_t i=0;i<json_object_array_length(value);i++) {
            json_object *child=json_object_array_get_idx(value,i),*shape=operator_shape(child);
            if(child && !shape) {json_object_put(result);return NULL;}
            json_object_array_add(result,shape);
        }
        return result;
    }
    return json_object_get(value);
}
static bool remember_shape(sqlite3 *db,const HhPeer *p,json_object *packet)
{
    json_object *form=operator_shape(get(packet,"strategy"));
    if(!form) return false;
    json_object *sorted=sorted_rule(form);json_object_put(form);
    if(!sorted) return false;
    const char *body=json_object_to_json_string_ext(sorted,JSON_C_TO_STRING_PLAIN);
    unsigned char bytes[SHA256_DIGEST_LENGTH];char sha[65];
    SHA256((const unsigned char *)body,strlen(body),bytes);json_object_put(sorted);
    for(size_t i=0;i<sizeof bytes;i++) snprintf(sha+2*i,3,"%02x",bytes[i]);
    return apply(statement(db,"INSERT OR IGNORE INTO witness_shapes VALUES(?,?,?)","sss",p->scope,str(packet,"strategy_id"),sha));
}
static bool keep_component(sqlite3 *db,const HhPeer *p,json_object *offer,const char *role,int64_t margin,int64_t now)
{
    json_object *rule=component_value(offer,role);
    if(!rule) return false;
    const char *kind=str(rule,strchr(role,':')?"op":"kind");
    if(!*kind) kind=*str(rule,"feature")?str(rule,"feature"):"value";
    char id[65];
    if(!component_key(p,offer,role,id)) return false;
    return apply(statement(db,"INSERT INTO components(scope,source,id,role,kind,offer_id,margin,created) VALUES(?,?,?,?,?,?,?,?) "
        "ON CONFLICT(scope,source,id) DO UPDATE SET offer_id=excluded.offer_id,margin=excluded.margin,created=excluded.created "
        "WHERE excluded.margin>=components.margin OR components.created<?","sisssslll",p->scope,p->index,id,role,kind,
        str(offer,"offer_id"),margin,now,now-HH_OFFER_TTL)) && apply(statement(db,"DELETE FROM components WHERE rowid IN(SELECT rowid FROM components "
        "WHERE scope=? AND source=? AND role=? AND kind=? ORDER BY created DESC,rowid DESC LIMIT -1 OFFSET 4)","siss",p->scope,p->index,role,kind));
}
static bool keep_subtrees(sqlite3 *db,const HhPeer *p,json_object *offer,json_object *node,char role[56],size_t len,int64_t margin,int64_t now)
{
    json_object *args=get(node,"args");
    if(!args || len>=53) return true;
    for(unsigned i=0;i<2 && i<json_object_array_length(args);i++) {
        json_object *child=json_object_array_get_idx(args,i);
        if(!json_object_is_type(child,json_type_object)) continue;
        role[len]=(char)('0'+i);role[len+1]=0;
        int units;
        if(hh_expression_units(child,0,&units) && !keep_component(db,p,offer,role,margin,now)) return false;
        if(!keep_subtrees(db,p,offer,child,role,len+1,margin,now)) return false;
    }
    role[len]=0;return true;
}
static bool contains_part(json_object *node,json_object *part,unsigned depth)
{
    if(!node || depth>48) return false;
    if(json_object_equal(node,part)) return true;
    json_object *args=get(node,"args");
    for(size_t i=0;args && i<json_object_array_length(args);i++)
        if(contains_part(json_object_array_get_idx(args,i),part,depth+1)) return true;
    return false;
}
static bool inherited_part(json_object *offer,json_object *marker)
{
    const char *role=str(marker,"role");
    json_object *rule=get(get(offer,"strategy"),role[1]=='n'?"entry":"exit"),*part=get(marker,"value");
    return strchr(role,':')?contains_part(get(get(rule,"signal"),"expression"),part,0):json_object_equal(rule,part);
}
typedef struct {char id[65];unsigned depth;double weight;} Ancestor;
static bool credit_ancestors(sqlite3 *db,const HhPeer *p,json_object *child,const char *attempt,const char *donor,const char *local,double utility)
{
    Ancestor queue[128]={{.depth=0,.weight=1.}};
    snprintf(queue[0].id,sizeof queue[0].id,"%s",donor);
    size_t used=1;
    if(local && strcmp(local,donor)) {
        snprintf(queue[1].id,sizeof queue[1].id,"%s",local);
        queue[0].weight=queue[1].weight=.5;used=2;
    }
    for(size_t cursor=0;cursor<used && used<128;cursor++) {
        const Ancestor *node=&queue[cursor];
        if(node->depth>=8) continue;
        sqlite3_stmt *q=statement(db,"SELECT parent,source,generation,family,target,mode,component,count(*) OVER() FROM ancestry WHERE scope=? AND child=? ORDER BY parent","ss",p->scope,node->id);
        if(!q) return false;
        int rc;
        while((rc=sqlite3_step(q))==SQLITE_ROW) {
            const char *id=(const char *)sqlite3_column_text(q,0);
            bool seen=!strcmp(id,str(child,"strategy_id"));
            for(size_t i=0;!seen && i<used;i++) seen=!strcmp(id,queue[i].id);
            if(seen || used==128) continue;
            const char *raw=(const char *)sqlite3_column_text(q,6);
            if(raw) {
                json_object *marker=json_tokener_parse(raw);
                bool kept=marker && inherited_part(child,marker);
                json_object_put(marker);
                if(!kept) continue;
            }
            double weight=node->weight*.5/sqlite3_column_int(q,7);
            Ancestor *next=&queue[used++];snprintf(next->id,sizeof next->id,"%s",id);
            next->depth=node->depth+1;next->weight=weight;
            int source=sqlite3_column_int(q,1),target=sqlite3_column_int(q,4);
            if(source<0) continue;
            const char *gen=(const char *)sqlite3_column_text(q,2),*family=(const char *)sqlite3_column_text(q,3),*mode=(const char *)sqlite3_column_text(q,5);
            bool ok=apply(statement(db,"INSERT INTO ancestral_gain VALUES(?,?,?,?,?,?,?,?) ON CONFLICT DO UPDATE SET weight=weight+excluded.weight,gain=gain+excluded.gain",
                "sissisdd",p->scope,source,gen,family,target,mode,weight,weight*utility)) &&
                apply(statement(db,"UPDATE source_feedback SET revision=(SELECT max(revision)+1 FROM source_feedback) WHERE scope=? AND source=? AND generation=? AND family=? AND target=? AND mode=?",
                "sissis",p->scope,source,gen,family,target,mode)) &&
                apply(statement(db,"INSERT OR IGNORE INTO evidence.credit_paths SELECT ?,?,?,?,?,? WHERE EXISTS(SELECT 1 FROM study_scopes WHERE scope=?)",
                "sssidds",p->scope,attempt,id,(int)next->depth,weight,weight*utility,p->scope));
            if(!ok) {sqlite3_finalize(q);return false;}
        }
        sqlite3_finalize(q);if(rc!=SQLITE_DONE) return false;
    }
    return true;
}
static bool record_ancestry(sqlite3 *db,const HhPeer *p,json_object *child,int64_t now)
{
    json_object *d=get(child,"development");
    const char *attempt=str(d,"attempt_id"),*candidate=str(child,"strategy_id");
    if(!*attempt) return true;
    sqlite3_stmt *q=statement(db,"SELECT a.donor_id,a.source,o.generation,o.archive,o.family,a.mode,a.local_parent,a.local_parent_kind,"
        "a.reservation,o.body,a.utility FROM attempts a JOIN offers o ON o.id=a.offer_id WHERE a.id=? AND a.candidate_id=? AND a.finished IS NOT NULL",
        "ss",attempt,candidate);
    if(!q) return false;
    int rc=sqlite3_step(q);
    if(rc!=SQLITE_ROW) {sqlite3_finalize(q);return rc==SQLITE_DONE;}
    const char *donor=(const char *)sqlite3_column_text(q,0),*mode=(const char *)sqlite3_column_text(q,5);
    const char *local=(const char *)sqlite3_column_text(q,6),*kind=(const char *)sqlite3_column_text(q,7);
    char family[112];snprintf(family,sizeof family,"%c:%s",!strcmp((const char *)sqlite3_column_text(q,3),"elite")?'E':'F',sqlite3_column_text(q,4));
    json_object *marker=NULL;
    if(!strcmp(mode,"component")) {
        json_object *reservation=json_tokener_parse((const char *)sqlite3_column_text(q,8)),*original=json_tokener_parse((const char *)sqlite3_column_text(q,9));
        const char *role=str(reservation,"component_role");
        json_object *value=component_value(original,role);
        if(value) {
            marker=json_object_new_object();
            if(marker) {json_object_object_add(marker,"role",json_object_new_string(role));json_object_object_add(marker,"value",json_object_get(value));}
        }
        json_object_put(reservation);json_object_put(original);
        if(!marker || !inherited_part(child,marker)) {json_object_put(marker);sqlite3_finalize(q);return true;}
    }
    bool ok=apply(statement(db,"INSERT OR IGNORE INTO ancestry VALUES(?,?,?,?,?,?,?,?,?,?)","sssississl",p->scope,candidate,donor,
        sqlite3_column_int(q,1),(const char *)sqlite3_column_text(q,2),family,p->index,mode,
        marker?json_object_to_json_string_ext(marker,JSON_C_TO_STRING_PLAIN):NULL,now));
    bool first=ok && sqlite3_changes(db)==1;
    if(ok && local && kind && !strcmp(kind,"executable_risk_sha256"))
        ok=apply(statement(db,"INSERT OR IGNORE INTO ancestry VALUES(?,?,?,-1,'','',?,'component',NULL,?)","sssil",p->scope,candidate,local,p->index,now));
    if(first && ok && sqlite3_column_type(q,10)!=SQLITE_NULL) {
        double utility=sqlite3_column_double(q,10);
        ok=credit_ancestors(db,p,child,attempt,donor,kind && !strcmp(kind,"executable_risk_sha256")?local:NULL,utility);
    }
    json_object_put(marker);sqlite3_finalize(q);return ok;
}
HhOfferResult hh_archive_offer(sqlite3 *db,const HhPeer *p,json_object *offer)
{
    json_object *desc=get(offer,"strategy"),*d=get(offer,"development");
    const char *id=str(offer,"offer_id"),*strategy=str(offer,"strategy_id"),*archive=str(offer,"archive");
    if(!keys(offer," schema scope context role generation offer_id strategy_id archive strategy development executable margin_cents ") ||
       strcmp(str(offer,"schema"),"hh-offer/2") || strcmp(str(offer,"role"),"development") ||
       (strcmp(archive,"elite") && strcmp(archive,"frontier")) ||
       !json_object_is_type(get(offer,"margin_cents"),json_type_int))
        return (HhOfferResult){422,HH_OFFER_ENVELOPE};
    if(strcmp(str(offer,"scope"),p->scope) || strcmp(str(offer,"context"),p->context) ||
       strcmp(str(offer,"generation"),p->generation))
        return (HhOfferResult){422,HH_OFFER_SCOPE};
    if(!hex(strategy,64) || !hex(id,64) || !matches_id(p,(unsigned)p->index,offer))
        return (HhOfferResult){422,HH_OFFER_IDENTITY};
    if(!valid_development(p,d,false) || (!strcmp(archive,"elite") && !json_object_get_boolean(get(d,"complete"))))
        return (HhOfferResult){422,HH_OFFER_DEVELOPMENT};
    if(!allowed_descriptor(desc)) return (HhOfferResult){422,HH_OFFER_DESCRIPTOR};
    if(!matches_executable(get(offer,"executable"),strategy)) return (HhOfferResult){422,HH_OFFER_EXECUTABLE};
    if (p->index >= HH_MVGP_FIRST && !strcmp(p->context, p->cohort) && json_object_get_boolean(get(d, "complete"))) {
        const int state = fleet_admission_state(db, p, strategy, p->index);
        if (state < 0) return (HhOfferResult){503,HH_OFFER_STORAGE};
        if (state == 2) return (HhOfferResult){429,HH_OFFER_ADMISSION_PENDING};
    }
    const char *dir=str(desc,"direction"),*entry=str(get(desc,"entry"),"kind"),*exit=str(get(desc,"exit"),"kind");
    const char *const kinds[]={"formula","ema_cross","time","channel_midpoint","channel_breakout","rsi_cross","rsi_state"};
    if((strcmp(dir,"long") && strcmp(dir,"short") && strcmp(dir,"both")) || known(entry,kinds,7)<0 || known(exit,kinds,7)<0)
        return (HhOfferResult){422,HH_OFFER_FAMILY};
    char family[96];snprintf(family,sizeof family,"%s:%s:%s",dir,entry,exit);
    const char *body=json_object_to_json_string_ext(offer,JSON_C_TO_STRING_PLAIN);
    int withdrawn=scalar(statement(db,"SELECT EXISTS(SELECT 1 FROM withdrawn WHERE id=?)","s",id));
    if(withdrawn) return withdrawn>0?(HhOfferResult){410,HH_OFFER_WITHDRAWN}:(HhOfferResult){503,HH_OFFER_STORAGE};
    if(get(d,"attempt_id") || get(d,"parent_strategy_id") || get(d,"parent_offer_id")) {
        if(!uuid(str(d,"attempt_id")) || !hex(str(d,"parent_strategy_id"),64) || !hex(str(d,"parent_offer_id"),64) ||
           !strcmp(str(d,"parent_strategy_id"),strategy)) return (HhOfferResult){422,HH_OFFER_ANCESTRY};
        int linked=scalar(statement(db,"SELECT count(*) FROM attempts WHERE id=? AND scope=? AND target=? AND generation=? AND "
            "offer_id=? AND donor_id=? AND candidate_id=? AND mode IN('component','variation')","ssissss",str(d,"attempt_id"),p->scope,p->index,p->generation,
            str(d,"parent_offer_id"),str(d,"parent_strategy_id"),strategy));
        if(!linked) {
            linked=scalar(statement(db,"SELECT count(*) FROM late_children WHERE id=? AND scope=? AND target=? AND generation=? "
                "AND offer_id=? AND donor_id=? AND candidate_id=?","ssissss",str(d,"attempt_id"),p->scope,p->index,p->generation,
                str(d,"parent_offer_id"),str(d,"parent_strategy_id"),strategy));
            if(!linked && scalar(statement(db,"SELECT count(*) FROM withdrawn WHERE id=?","s",str(d,"parent_offer_id")))==1)
                return (HhOfferResult){410,HH_OFFER_PARENT_WITHDRAWN};
        }
        if(linked!=1) return linked==0?(HhOfferResult){429,HH_OFFER_ANCESTRY_PENDING}:(HhOfferResult){503,HH_OFFER_STORAGE};
    }
    int64_t now=time(NULL),margin=json_object_get_int64(get(offer,"margin_cents"));
    sqlite3_stmt *old=statement(db,"SELECT body,source FROM offers WHERE id=? AND scope=?","ss",id,p->scope);
    if(!old) return (HhOfferResult){503,HH_OFFER_STORAGE};
    int rc=sqlite3_step(old);
    if(rc==SQLITE_ROW) {
        const char *stored=(const char *)sqlite3_column_text(old,0);
        const bool same_source=sqlite3_column_int(old,1)==p->index;
        bool same=same_source && !strcmp(stored,body);
        if(!same && same_source && p->index>=HH_MVGP_FIRST && !strcmp(p->context,p->cohort)) {
            json_object *previous=parse_offer(stored);
            const char *context=str(previous,"context");
            same=hex(context,64) && strcmp(context,p->context) &&
                !strcmp(str(previous,"generation"),p->generation) &&
                !strcmp(str(previous,"strategy_id"),strategy);
            json_object_put(previous);
        }
        sqlite3_finalize(old);
        return same?(HhOfferResult){.status=204}:(HhOfferResult){422,HH_OFFER_CONFLICT};
    }
    sqlite3_finalize(old);
    if(rc!=SQLITE_DONE) return (HhOfferResult){503,HH_OFFER_STORAGE};
    if(!writer_room(db)) return (HhOfferResult){429,HH_OFFER_BACKPRESSURE};
    if(sqlite3_exec(db,"BEGIN IMMEDIATE",NULL,NULL,NULL)!=SQLITE_OK) return (HhOfferResult){503,HH_OFFER_STORAGE};
    bool ok=apply(statement(db,"INSERT INTO offers(id,scope,source,generation,strategy_id,archive,family,margin,created,body,binary) "
                         "VALUES(?,?,?,?,?,?,?,?,?,?,?)","ssissssllss",id,p->scope,p->index,p->generation,strategy,archive,family,margin,now,body,p->binary));
    if(ok && *p->catalog) ok=apply(statement(db,"INSERT INTO offer_catalogs VALUES(?,?)","ss",id,p->catalog));
    uint32_t observed=0,profitable=0;double yearly[HH_MAX_YEARS]={0},sum_abs=0;
    json_object *years=get(d,"years");
    for(size_t i=0;i<json_object_array_length(years);i++) {
        json_object *row=json_object_array_get_idx(years,i);
        for(int j=0;j<p->count;j++) if(p->years[j]==json_object_get_int(get(row,"year"))) {
            if(get(row,"net_cents")) {
                observed|=UINT32_C(1)<<j;yearly[j]=json_object_get_double(get(row,"net_cents"));
                sum_abs+=fabs(yearly[j]);
            }
            if(json_object_get_int64(get(row,"net_cents"))>0) profitable|=UINT32_C(1)<<j;
        }
    }
    char profile[HH_MAX_YEARS+1],behavior[HH_MAX_YEARS+50];
    for(int y=0;y<p->count;y++) profile[y]=(observed&(UINT32_C(1)<<y))?
        hh_offer_net_band(yearly[y],sum_abs):'?';
    profile[p->count]=0;
    snprintf(behavior,sizeof behavior,"%08" PRIx32 ":%08" PRIx32 ":%u:%u:%s",observed,profitable,
        hh_offer_activity_band(years),hh_offer_risk_band(d),profile);
    if(ok) ok=apply(statement(db,"INSERT INTO offer_traits VALUES(?,?,?)","ssi",id,behavior,(int)json_object_array_length(years))) && remember_shape(db,p,offer);
    if(ok) ok=apply(statement(db,"UPDATE retirement_reason SET reason='same_executable'","")) &&
        apply(statement(db,"UPDATE offers SET active=0 WHERE id=? AND EXISTS(SELECT 1 FROM offers WHERE scope=? AND strategy_id=? AND archive=? "
            "AND active=1 AND id<>? AND created>?)","sssssl",id,p->scope,strategy,archive,id,now-HH_OFFER_TTL));
    if(ok) ok=apply(statement(db,"UPDATE retirement_reason SET reason='family_diversity_limit'","")) &&
        apply(statement(db,"UPDATE offers SET active=0 WHERE id IN(SELECT o.id FROM offers o LEFT JOIN offer_traits t ON t.id=o.id "
             "WHERE o.scope=? AND o.source=? AND o.archive=? AND o.family=? AND active=1 ORDER BY "
             "CASE WHEN ? THEN row_number() OVER(PARTITION BY t.behavior ORDER BY t.observed DESC,o.margin DESC,o.strategy_id) ELSE 0 END,"
             "t.observed DESC,o.margin DESC,o.strategy_id LIMIT -1 OFFSET ?)","sissii",p->scope,p->index,archive,family,(int)diversified,(int)family_capacity));
    if(ok) ok=apply(statement(db,"UPDATE retirement_reason SET reason='archive_family_coverage'","")) &&
        apply(statement(db,"UPDATE offers SET active=0 WHERE id IN(SELECT id FROM offers WHERE scope=? AND source=? AND archive=? AND active=1 "
             "ORDER BY CASE WHEN ? THEN row_number() OVER(PARTITION BY family ORDER BY margin DESC,strategy_id) ELSE 0 END,margin DESC,strategy_id "
             "LIMIT -1 OFFSET ?)","sisii",p->scope,p->index,archive,(int)diversified,(int)archive_capacity));
    if(ok) ok=keep_component(db,p,offer,"entry",margin,now) && keep_component(db,p,offer,"exit",margin,now);
    if(ok) ok=record_ancestry(db,p,offer,now);
    const char *const sides[]={"entry","exit"};
    for(int side=0;ok && side<2;side++) {
        char path[56];snprintf(path,sizeof path,"%s:",sides[side]);
        json_object *signal=get(get(desc,sides[side]),"signal");
        ok=keep_subtrees(db,p,offer,get(signal,"expression"),path,strlen(path),margin,now);
    }
    if(ok && sqlite3_exec(db,"COMMIT",NULL,NULL,NULL)==SQLITE_OK) return (HhOfferResult){.status=204};
    sqlite3_exec(db,"ROLLBACK",NULL,NULL,NULL);
    return (HhOfferResult){503,HH_OFFER_STORAGE};
}
static bool live_fleet_reuse(const HhPeer *p)
{
    return p->index >= HH_MVGP_FIRST && !strcmp(p->context,p->cohort);
}

static int qualified_adapter(sqlite3 *db,const HhPeer *p,const char *id,bool exact,json_object *offer)
{
    if(!*p->binary || !*p->labels) return 0;
    if (p->index >= HH_MVGP_FIRST && exact) {
        if(!offer || !*p->catalog || strcmp(str(offer,"offer_id"),id)) return 0;
        sqlite3_stmt *fleet = statement(db, "SELECT o.strategy_id,o.source FROM offers o JOIN offer_catalogs c "
            "ON c.offer_id=o.id WHERE o.id=? AND o.scope=? AND o.generation=? AND c.catalog=?",
            "ssss", id, p->scope, p->generation, p->catalog);
        const int rc = fleet ? sqlite3_step(fleet) : SQLITE_ERROR;
        int result = rc == SQLITE_DONE ? 0 : -1;
        if (rc == SQLITE_ROW) {
            const int source = sqlite3_column_int(fleet, 1);
            const char *strategy = (const char *)sqlite3_column_text(fleet, 0);
            result = source >= HH_MVGP_FIRST && source < HH_WORKERS && source != p->index &&
                (p->edge_mask & hh_edge((unsigned)source,(unsigned)p->index)) &&
                strategy && !strcmp(strategy,str(offer,"strategy_id")) &&
                matches_id(p,(unsigned)source,offer);
        }
        sqlite3_finalize(fleet);
        return result;
    }
    sqlite3_stmt *q=statement(db,"SELECT s.shape,o.strategy_id,o.source,o.binary FROM offers o JOIN witness_shapes s "
        "ON s.scope=o.scope AND s.strategy=o.strategy_id WHERE o.id=? AND o.scope=?","ss",id,p->scope);
    int verdict=0,rc=q?sqlite3_step(q):SQLITE_ERROR;
    if(rc==SQLITE_ROW) verdict=scalar(statement(db,"SELECT ((?=0 AND count(*)>=2) OR coalesce(max(f.strategy=? AND f.matched>0),0)) AND max(f.diverged)=0 "
        "FROM fidelity_witness f JOIN witness_shapes s ON s.scope=f.scope AND s.strategy=f.strategy "
        "WHERE f.scope=? AND s.shape=? AND f.source=? AND f.target=? AND f.donor_binary=? AND f.receiver_binary=? "
        "AND f.labels=? AND (f.matched>0 OR f.diverged>0)","isssiisss",(int)exact,(const char *)sqlite3_column_text(q,1),p->scope,
        (const char *)sqlite3_column_text(q,0),sqlite3_column_int(q,2),p->index,(const char *)sqlite3_column_text(q,3),p->binary,p->labels));
    sqlite3_finalize(q);return rc==SQLITE_ROW || rc==SQLITE_DONE?verdict:-1;
}

static bool qualified_development_evidence(const HhPeer *p,json_object *offer)
{
    json_object *development=get(offer,"development");
    if(strcmp(str(offer,"role"),"development") || strcmp(str(offer,"context"),p->context) ||
       strcmp(str(offer,"scope"),p->scope) || !*p->labels || strcmp(str(development,"label_profile"),p->labels) ||
       !valid_development(p,development,false) || !get(development,"observed_from") || !get(development,"observed_until") ||
       !get(development,"drawdown_pct")) return false;
    time_t until=(time_t)json_object_get_int64(get(development,"observed_until"));
    struct tm end;
    json_object *years=get(development,"years");
    if(!gmtime_r(&until,&end) || !json_object_array_length(years)) return false;
    bool complete=json_object_get_boolean(get(development,"complete"));
    if(live_fleet_reuse(p) &&
       (!complete || strcmp(str(offer,"generation"),p->generation) ||
        json_object_get_int64(get(development,"observed_from"))!=p->from ||
        json_object_get_int64(get(development,"observed_until"))!=p->until ||
        !hex(str(development,"ledger_sha256"),64))) return false;
    for(size_t i=0;i<json_object_array_length(years);i++) {
        json_object *row=json_object_array_get_idx(years,i);
        if(!get(row,"net_cents") || !get(row,"trades") ||
           (!complete && json_object_get_int(get(row,"year"))>=end.tm_year+1900)) return false;
    }
    return matches_executable(get(offer,"executable"),str(offer,"strategy_id"));
}

static void add_development_outcome(json_object *offer,const HhPeer *p,bool annual_drawdown)
{
    char key[65];
    if(!mgen_context_evaluation_key(p->context,str(offer,"strategy_id"),key)) return;
    json_object *outcome=json_object_new_object();
    json_object *mask=hh_development_learning_mask(get(offer,"development"),annual_drawdown);
    if(!outcome || !mask) {json_object_put(outcome);json_object_put(mask);return;}
    json_object_object_add(outcome,"schema",json_object_new_string("mgen-outcome/1"));
    json_object_object_add(outcome,"data_role",json_object_new_string("development"));
    json_object_object_add(outcome,"evaluation_key",json_object_new_string(key));
    json_object_object_add(outcome,"projection",json_object_new_string("hh-development/2"));
    json_object_object_add(outcome,"reusable_learning_mask",mask);
    json_object_object_add(offer,"development_outcome",outcome);
}

json_object *hh_archive_next(sqlite3 *db,const HhPeer *p,int source)
{
    sqlite3_stmt *q=statement(db,"SELECT body,created FROM offers o WHERE scope=? AND source=? AND active=1 AND created>? "
        "AND NOT EXISTS(SELECT 1 FROM receipts r WHERE r.offer_id=o.id AND target=? AND generation=? AND delivery='' AND inbox=?) "
        "ORDER BY created DESC,rowid DESC LIMIT 1","siliss",p->scope,source,(int64_t)time(NULL)-HH_OFFER_TTL,p->index,p->generation,p->inbox);
    json_object *offer=NULL;
    if(q && sqlite3_step(q)==SQLITE_ROW) {
        offer=parse_offer((const char *)sqlite3_column_text(q,0));
        if(offer) {
            char entry[65],exit[65];
            if(!component_key(p,offer,"entry",entry) || !component_key(p,offer,"exit",exit)) {
                json_object_put(offer);sqlite3_finalize(q);return NULL;
            }
            json_object *components=json_object_new_object();
            if(!components) {json_object_put(offer);sqlite3_finalize(q);return NULL;}
            json_object_object_add(components,"entry",json_object_new_string(entry));
            json_object_object_add(components,"exit",json_object_new_string(exit));
            json_object_object_add(offer,"component_ids",components);
            json_object_object_add(offer,"offered_at",json_object_new_int64(sqlite3_column_int64(q,1)));
            json_object_object_add(offer,"expires_at",json_object_new_int64(sqlite3_column_int64(q,1)+HH_OFFER_TTL));
            bool annual_drawdown=hh_lstm_worker((unsigned)p->index) && hh_lstm_worker((unsigned)source);
            const bool live=!strcmp(p->context,p->cohort);
            bool reusable=qualified_development_evidence(p,offer) && qualified_adapter(db,p,str(offer,"offer_id"),live,offer)==1;
            if(live && reusable) json_object_object_add(offer,"reuse_exact_witness",json_object_new_boolean(true));
            json_object_object_add(offer,"reuse_qualified",json_object_new_boolean(reusable));
            json_object_object_add(offer,"reuse_observations",json_object_new_string(annual_drawdown?
                "annual-net-trades-dd:global-dd":"annual-net-trades:global-dd"));
            if(reusable) add_development_outcome(offer,p,annual_drawdown);
        }
    }
    sqlite3_finalize(q);
    if(offer || (strcmp(p->mode,"all") && strcmp(p->mode,"placebo") && strcmp(p->mode,"component"))) goto describe;
    q=statement(db,"SELECT o.body,c.created,c.id,c.role FROM components c JOIN offers o ON o.id=c.offer_id "
        "WHERE c.scope=? AND c.source=? AND c.created>? AND (o.active=0 OR c.role LIKE '%:%') AND NOT EXISTS(SELECT 1 FROM receipts r WHERE r.offer_id=c.offer_id AND "
        "target=? AND generation=? AND delivery=c.id AND inbox=?) ORDER BY c.created DESC,c.id LIMIT 1","siliss",p->scope,source,
        (int64_t)time(NULL)-HH_OFFER_TTL,p->index,p->generation,p->inbox);
    if(q && sqlite3_step(q)==SQLITE_ROW) {
        offer=parse_offer((const char *)sqlite3_column_text(q,0));
        if(offer) {
            json_object_object_add(offer,"offered_at",json_object_new_int64(sqlite3_column_int64(q,1)));
            json_object_object_add(offer,"expires_at",json_object_new_int64(sqlite3_column_int64(q,1)+HH_OFFER_TTL));
            json_object_object_add(offer,"delivery_class",json_object_new_string("component"));
            json_object_object_add(offer,"component_sha256",json_object_new_string((const char *)sqlite3_column_text(q,2)));
            json_object_object_add(offer,"component_role",json_object_new_string((const char *)sqlite3_column_text(q,3)));
        }
    }
    sqlite3_finalize(q);
describe:
    if(offer && *p->catalog) {
        sqlite3_stmt *domain=statement(db,"SELECT c.catalog,o.binary FROM offer_catalogs c JOIN offers o ON o.id=c.offer_id WHERE c.offer_id=?","s",str(offer,"offer_id"));
        if(domain && sqlite3_step(domain)==SQLITE_ROW) {
            json_object_object_add(offer,"donor_catalog",json_object_new_string((const char *)sqlite3_column_text(domain,0)));
            if(sqlite3_column_type(domain,1)==SQLITE_TEXT)
                json_object_object_add(offer,"donor_binary",json_object_new_string((const char *)sqlite3_column_text(domain,1)));
        }
        sqlite3_finalize(domain);
        json_object_object_add(offer,"receiver_catalog",json_object_new_string(p->catalog));
    }
    return offer;
}
bool hh_archive_ack(sqlite3 *db,const HhPeer *p,const char *id,const char *delivery,int64_t *confirmed_at)
{
    *confirmed_at=0;
    int64_t now=time(NULL);
    if(sqlite3_exec(db,"BEGIN IMMEDIATE",NULL,NULL,NULL)!=SQLITE_OK) return false;
    bool ok=apply(statement(db,"INSERT INTO receipts(offer_id,target,generation,delivery,at,inbox) SELECT ?,?,?,?,?,? WHERE EXISTS(SELECT 1 FROM offers WHERE id=?) "
                           "ON CONFLICT(offer_id,target,generation,delivery) DO UPDATE SET inbox=excluded.inbox,at=excluded.at WHERE inbox<>excluded.inbox",
                           "sisslss",id,p->index,p->generation,delivery,now,p->inbox,id));
    if(ok) ok=apply(statement(db,"INSERT OR IGNORE INTO inbox_receipts SELECT ?,?,?,?,?,? WHERE EXISTS(SELECT 1 FROM offers WHERE id=?)",
                             "sisssls",id,p->index,p->generation,delivery,p->inbox,now,id));
    const bool recorded=ok && sqlite3_changes(db)>0;
    if(ok && sqlite3_exec(db,"COMMIT",NULL,NULL,NULL)==SQLITE_OK) {
        if(recorded) *confirmed_at=now;
        return true;
    }
    sqlite3_exec(db,"ROLLBACK",NULL,NULL,NULL);return false;
}
bool hh_archive_latest_delivery(sqlite3 *db,const HhPeer *p,HhDelivery *delivery)
{
    *delivery=(HhDelivery){0};
    sqlite3_stmt *q=statement(db,"SELECT o.source,r.target,r.at FROM inbox_receipts r JOIN offers o ON o.id=r.offer_id "
        "WHERE r.generation=? AND o.generation=r.generation AND o.scope=? AND o.source BETWEEN ? AND ? "
        "AND r.target BETWEEN ? AND ? AND r.target<>o.source ORDER BY r.at DESC LIMIT 1",
        "ssiiii",p->generation,p->scope,HH_MVGP_FIRST,HH_WORKERS-1,HH_MVGP_FIRST,HH_WORKERS-1);
    if(!q) return false;
    const int rc=sqlite3_step(q);
    if(rc==SQLITE_ROW) *delivery=(HhDelivery){sqlite3_column_int(q,0),sqlite3_column_int(q,1),sqlite3_column_int64(q,2)};
    sqlite3_finalize(q);
    return rc==SQLITE_ROW || rc==SQLITE_DONE;
}
int hh_archive_work_policy(sqlite3 *db,const HhPeer *p)
{
    const int cost_version=p->cost_version;
    if(!apply(statement(db,"INSERT OR IGNORE INTO work_policy(scope,cap,initial,receiver_total,independent_floor,cost_version) "
        "VALUES(?,?,?,?,?,?)","slllli",p->scope,p->family_limit_ns,p->initial_cost_ns,p->receiver_total_ns,p->independent_floor_ns,cost_version))) return 503;
    int match=scalar(statement(db,"SELECT count(*) FROM work_policy WHERE scope=? AND cap=? AND initial=? AND receiver_total=? "
        "AND independent_floor=? AND cost_version=?","slllli",p->scope,p->family_limit_ns,p->initial_cost_ns,p->receiver_total_ns,p->independent_floor_ns,cost_version));
    if(match!=1) return match==0?409:503;
    if(p->receiver_total_ns) {
        if(!apply(statement(db,"INSERT OR IGNORE INTO evidence.receiver_work_policy VALUES(?,?,?,?,?,?)",
            "slllli",p->scope,p->family_limit_ns,p->initial_cost_ns,p->receiver_total_ns,p->independent_floor_ns,cost_version))) return 503;
        match=scalar(statement(db,"SELECT count(*) FROM evidence.receiver_work_policy WHERE scope=? AND cap_ns=? AND initial_ns=? "
            "AND total_ns=? AND independent_ns=? AND cost_version=?",
            "slllli",p->scope,p->family_limit_ns,p->initial_cost_ns,p->receiver_total_ns,p->independent_floor_ns,cost_version));
        if(match!=1) return match==0?409:503;
    }
    if(*p->catalog && !apply(statement(db,"INSERT OR IGNORE INTO adapter_catalogs VALUES(?,?)","ss",p->catalog,p->catalog_definition))) return 503;
    if(strcmp(p->cohort,p->context)) {
        const char *ordering=diversified?"diversity":"margin";
        if(!apply(statement(db,"INSERT OR IGNORE INTO evidence.archive_policies VALUES(?,?,?,?,'annual-net-shares/1')","ssii",
            p->scope,ordering,(int)family_capacity,(int)archive_capacity))) return 503;
        int same=scalar(statement(db,"SELECT count(*) FROM evidence.archive_policies WHERE scope=? AND ordering=? AND family_capacity=? AND archive_capacity=?",
                                  "ssii",p->scope,ordering,(int)family_capacity,(int)archive_capacity));
        if(same!=1) return same<0?503:422;
        if(*p->catalog && !apply(statement(db,"INSERT OR IGNORE INTO evidence.run_catalogs VALUES(?,?,?,?,?,?)","sissss",
            p->scope,p->index,p->generation,p->inbox,p->catalog,p->catalog_definition))) return 503;
        if(!apply(statement(db,"INSERT OR IGNORE INTO study_scopes VALUES(?,?)","ss",p->scope,p->cohort)) ||
           !apply(statement(db,"INSERT OR IGNORE INTO evidence.runs VALUES(?,?,?,?,?,?,?,?,?)","sissssssl",
                   p->scope,p->index,p->generation,p->inbox,p->cohort,p->context,p->binary,p->labels,(int64_t)time(NULL)))) return 503;
    }
    return 204;
}

typedef struct {
    int64_t family_remaining,estimate,reserved,charged,denied;
} ReceiverWork;

static int64_t capped_add(int64_t a,int64_t b)
{
    return b>INT64_MAX-a?INT64_MAX:a+b;
}

static int64_t available_work(int64_t ceiling,int64_t reserved,int64_t charged)
{
    if(charged>=ceiling) return 0;
    ceiling-=charged;
    return reserved>=ceiling?0:ceiling-reserved;
}

static bool receiver_work(sqlite3 *db,const HhPeer *p,const char *family,const char *mode,ReceiverWork *work)
{
    const bool needs_receiver=p->receiver_total_ns>0;
    sqlite3_stmt *q=needs_receiver?
        statement(db,"SELECT reserved,charged,measured,samples,mode,family,denied FROM family_work WHERE scope=? AND target=?",
                  "si",p->scope,p->index):
        statement(db,"SELECT reserved,charged,measured,samples,mode,family,denied FROM family_work WHERE scope=? AND target=? AND family=?",
                  "sis",p->scope,p->index,family);
    if(!q) return false;
    int rc;
    *work=(ReceiverWork){.family_remaining=p->family_limit_ns,.estimate=p->initial_cost_ns};
    while((rc=sqlite3_step(q))==SQLITE_ROW) {
        int64_t reserved=sqlite3_column_int64(q,0),charged=sqlite3_column_int64(q,1);
        int64_t measured=sqlite3_column_int64(q,2),samples=sqlite3_column_int64(q,3),denied=sqlite3_column_int64(q,6);
        if(reserved<0 || charged<0 || measured<0 || samples<0 || denied<0) {rc=SQLITE_CORRUPT;break;}
        if(needs_receiver) {
            work->reserved=capped_add(work->reserved,reserved);
            work->charged=capped_add(work->charged,charged);
            work->denied=capped_add(work->denied,denied);
        }
        if(family && !strcmp(family,(const char *)sqlite3_column_text(q,5))) {
            work->family_remaining=available_work(work->family_remaining,reserved,charged);
            if(samples && !strcmp(mode,(const char *)sqlite3_column_text(q,4)))
                work->estimate=measured/samples+(measured%samples!=0);
        }
    }
    sqlite3_finalize(q);
    return rc==SQLITE_DONE;
}

static int64_t work_forecast(sqlite3 *db,const HhPeer *p,const char *family,const char *mode,ReceiverWork *work)
{
    if(!receiver_work(db,p,family,mode,work)) return -1;
    if(work->estimate<1) work->estimate=1;
    if(work->estimate>work->family_remaining || (p->receiver_total_ns && work->estimate>
        available_work(p->receiver_total_ns-p->independent_floor_ns,work->reserved,work->charged))) return 0;
    return work->estimate;
}

static bool record_receiver_admission(sqlite3 *db,const HhPeer *p,const ReceiverWork *work,
                                      const char *attempt,int64_t now,bool admitted)
{
    if(!p->receiver_total_ns) return true;
    return apply(statement(db,"INSERT INTO evidence.receiver_work_admissions"
        "(scope,target,generation,attempt_id,at,forecast_ns,family_remaining_ns,reserved_before_ns,charged_before_ns,admitted)"
        "VALUES(?,?,?,?,?,?,?,?,?,?)","sissllllli",p->scope,p->index,p->generation,attempt,
        now,work->estimate,work->family_remaining,work->reserved,work->charged,(int)admitted));
}

json_object *hh_archive_receiver_work(sqlite3 *db,const HhPeer peers[HH_WORKERS])
{
    json_object *result=json_object_new_object();
    if(!result) return NULL;
    for(int target=0;target<HH_WORKERS;target++) {
        const HhPeer *p=&peers[target];
        if(!p->receiver_total_ns) continue;
        ReceiverWork work;
        if(!receiver_work(db,p,NULL,NULL,&work)) {json_object_put(result);return NULL;}
        json_object *row=json_object_new_object();
        if(!row) {json_object_put(result);return NULL;}
        const int64_t limit=p->receiver_total_ns-p->independent_floor_ns;
        json_object_object_add(row,"cohort",json_object_new_string(p->cohort));
        json_object_object_add(row,"generation",json_object_new_string(p->generation));
        json_object_object_add(row,"cost_model",json_object_new_string("dominant-clock/2"));
        json_object_object_add(row,"total_ns",json_object_new_int64(p->receiver_total_ns));
        json_object_object_add(row,"independent_floor_ns",json_object_new_int64(p->independent_floor_ns));
        json_object_object_add(row,"hh_limit_ns",json_object_new_int64(limit));
        json_object_object_add(row,"hh_reserved_ns",json_object_new_int64(work.reserved));
        json_object_object_add(row,"hh_charged_ns",json_object_new_int64(work.charged));
        json_object_object_add(row,"hh_remaining_ns",json_object_new_int64(available_work(limit,work.reserved,work.charged)));
        json_object_object_add(row,"hh_overrun_ns",json_object_new_int64(work.charged>limit?work.charged-limit:0));
        json_object_object_add(row,"denied",json_object_new_int64(work.denied));
        json_object_object_add(result,hh_worker_name((unsigned)target),row);
    }
    return result;
}

static int64_t relay_cpu_ns(void)
{
    struct timespec cpu;
    if(clock_gettime(CLOCK_THREAD_CPUTIME_ID,&cpu) || cpu.tv_sec<0 ||
       cpu.tv_sec>(INT64_MAX-cpu.tv_nsec)/INT64_C(1000000000)) return -1;
    return (int64_t)cpu.tv_sec*INT64_C(1000000000)+cpu.tv_nsec;
}

typedef struct {
    int64_t relay,elapsed,scoring,control,training,worker_charge;
    int64_t model_cpu,model_gpu,executor_cpu,preparation_cpu,resources,charge;
    const char *outcome;
} FamilyWork;

typedef struct {
    int64_t cpu;
    bool pooled;
} RelayLeaseWork;

static int64_t observed_cost(json_object *value,const char *key)
{
    json_object *field=get(value,key);
    return field?json_object_get_int64(field):-1;
}

static int64_t relay_elapsed(int64_t started)
{
    int64_t current=relay_cpu_ns();
    return started>=0 && current>=started?current-started:-1;
}

static bool relay_lease_work(sqlite3 *db,const char *id,RelayLeaseWork *work)
{
    sqlite3_stmt *q=statement(db,"SELECT phase,relay_cpu_ns FROM evidence.family_work_receipts WHERE attempt_id=? "
        "AND phase IN('reservation-v2','renewal-v2')","s",id);
    if(!q) return false;
    *work=(RelayLeaseWork){0};
    int rc;
    while((rc=sqlite3_step(q))==SQLITE_ROW) {
        work->pooled|=!strcmp((const char *)sqlite3_column_text(q,0),"reservation-v2");
        const int64_t cpu=sqlite3_column_int64(q,1);
        if(cpu<0 || cpu>INT64_MAX-work->cpu) {rc=SQLITE_CORRUPT;break;}
        work->cpu+=cpu;
    }
    sqlite3_finalize(q);
    return rc==SQLITE_DONE;
}

static int64_t largest_clock(int64_t elapsed,int64_t cpu,int64_t training)
{
    if(cpu>elapsed) elapsed=cpu;
    return training>elapsed?training:elapsed;
}

static bool record_family_work(sqlite3 *db,const char *id,const char *phase,int64_t at,const FamilyWork *work)
{
    sqlite3_stmt *q=statement(db,"INSERT INTO evidence.family_work_receipts SELECT id,?,?,scope,target,generation,family,mode,forecast,"
        "?,?,?,?,?,?,? FROM attempts WHERE id=? AND forecast IS NOT NULL","slllllllss",phase,at,work->relay,work->elapsed,
        work->scoring,work->control,work->training,work->worker_charge,work->outcome,id);
    if(!q) return false;
    const int64_t clocks[]={work->relay,work->elapsed,work->scoring,work->control,work->training,work->worker_charge};
    for(unsigned i=0;i<sizeof clocks/sizeof *clocks;i++)
        if(clocks[i]<0) sqlite3_bind_null(q,(int)i+3);
    return apply(q);
}

static bool update_selector_work(sqlite3 *db,const char *id,const FamilyWork *work)
{
    return apply(statement(db,"INSERT INTO selector_work_feedback SELECT a.scope,o.source,o.generation,"
        "(CASE WHEN o.archive='elite' THEN 'E:' ELSE 'F:' END)||o.family,a.target,a.mode,1,"
        "coalesce((SELECT total(relay_cpu_ns)*1e-9 FROM evidence.family_work_receipts WHERE attempt_id=a.id),0),"
        "max(0,?)*1e-9,max(0,?)*1e-9,max(0,?)*1e-9,"
        "EXISTS(SELECT 1 FROM evidence.family_work_receipts WHERE attempt_id=a.id AND relay_cpu_ns IS NOT NULL),?>=0,?>=0,?>=0 "
        "FROM attempts a JOIN offers o ON o.id=a.offer_id WHERE a.id=? ON CONFLICT DO UPDATE SET "
        "samples=samples+1,relay_cpu_sec=relay_cpu_sec+excluded.relay_cpu_sec,"
        "scoring_cpu_sec=scoring_cpu_sec+excluded.scoring_cpu_sec,control_cpu_sec=control_cpu_sec+excluded.control_cpu_sec,"
        "training_wall_sec=training_wall_sec+excluded.training_wall_sec,relay_samples=relay_samples+excluded.relay_samples,"
        "scoring_samples=scoring_samples+excluded.scoring_samples,control_samples=control_samples+excluded.control_samples,"
        "training_samples=training_samples+excluded.training_samples",
        "lllllls",work->scoring,work->control,work->training,work->scoring,work->control,work->training,id));
}

static bool charge_family_work(sqlite3 *db,const char *id,int64_t charged,int64_t measured)
{
    if(!charged && !measured) return true;
    return apply(statement(db,"UPDATE family_work SET charged=charged+?,measured=measured+? WHERE (scope,target,family,mode)="
        "(SELECT scope,target,family,mode FROM attempts WHERE id=? AND forecast IS NOT NULL) AND charged<=? AND measured<=?",
        "llsll",charged,measured,id,INT64_MAX-charged,INT64_MAX-measured)) && sqlite3_changes(db)==1;
}

static bool selector_resource_charge(sqlite3 *db,const char *id,int samples,int64_t charge)
{
    return apply(statement(db,"INSERT INTO selector_resource_feedback SELECT a.scope,o.source,o.generation,"
        "(CASE WHEN o.archive='elite' THEN 'E:' ELSE 'F:' END)||o.family,a.target,a.mode,?,?*1e-9 "
        "FROM attempts a JOIN offers o ON o.id=a.offer_id WHERE a.id=? ON CONFLICT DO UPDATE SET "
        "samples=samples+excluded.samples,charged_seconds=charged_seconds+excluded.charged_seconds","ils",samples,charge,id));
}

static bool settle_resources(sqlite3 *db,const HhPeer *p,const char *id,FamilyWork *work,
                             int64_t prior_relay,int64_t forecast,bool abandoned)
{
    const int64_t executor=amount(statement(db,"SELECT coalesce(sum(cpu_ns),0) FROM evidence.hint_executor_work "
                                                       "WHERE attempt_id=?","s",id));
    if(executor<0) return false;
    work->executor_cpu=executor;
    const int64_t components[]={work->scoring,work->control,work->model_cpu,work->model_gpu,executor,
        work->preparation_cpu,prior_relay,work->relay};
    work->resources=0;
    for(unsigned i=0;i<sizeof components/sizeof *components;i++) if(components[i]>0)
        work->resources=capped_add(work->resources,components[i]);
    const bool partial=work->scoring<0 || work->control<0 || work->relay<0 || work->preparation_cpu<0 ||
        (work->training>0 && (work->model_cpu<0 || work->model_gpu<0));
    const int64_t floor=partial || abandoned?forecast:0;
    work->charge=work->resources>floor?work->resources:floor;
    work->worker_charge=work->charge;
    if(work->charge<0) return false;
    sqlite3_stmt *q=statement(db,"INSERT INTO evidence.family_resource_work VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
        "ssisllllllll",id,p->scope,p->index,p->generation,work->model_cpu,work->model_gpu,executor,work->preparation_cpu,
        abandoned?forecast:0,work->resources,work->charge,floor);
    if(!q) return false;
    if(work->model_cpu<0) sqlite3_bind_null(q,5);
    if(work->model_gpu<0) sqlite3_bind_null(q,6);
    if(work->preparation_cpu<0) sqlite3_bind_null(q,8);
    const int64_t base=abandoned?forecast:0;
    return apply(q) && charge_family_work(db,id,work->charge-base,abandoned?0:work->charge) &&
        selector_resource_charge(db,id,abandoned?0:1,abandoned?0:work->charge);
}
static bool valid_decision(json_object *event,int opportunities,const char *offer,const char *mode,double probability)
{
    json_object *d=get(event,"decision");
    if(!d) return true;
    json_object *options=get(d,"options");
    int selected=json_object_get_int(get(d,"selected"));
    const char *rng=str(d,"rng");
    const char *policy=str(d,"policy"),*phase=str(d,"search_phase");
    bool known_policy=(!strcmp(policy,"family-ucb/1") && keys(d," policy rng selected options ")) ||
        (!strcmp(policy,"family-ucb/2") && keys(d," policy rng selected options search_phase ") &&
         (!strcmp(phase,"discovery") || !strcmp(phase,"refinement")));
    if(!known_policy || !hex(rng,16) ||
       !positive_integer(get(d,"selected")) || selected>=opportunities || !json_object_is_type(options,json_type_array) ||
       json_object_array_length(options)!=(size_t)opportunities) return false;
    double sum=0,weight=0;
    for(int i=0;i<opportunities;i++) {
        json_object *tuple=json_object_array_get_idx(options,(size_t)i);
        if(!json_object_is_type(tuple,json_type_array) || json_object_array_length(tuple)!=4) return false;
        json_object *id=json_object_array_get_idx(tuple,0),*component=json_object_array_get_idx(tuple,1);
        json_object *mode_id=json_object_array_get_idx(tuple,2),*w=json_object_array_get_idx(tuple,3);
        int index=json_object_get_int(mode_id);
        if(!json_object_is_type(id,json_type_string) || !hex(json_object_get_string(id),64) ||
           (component && (!json_object_is_type(component,json_type_string) || !hex(json_object_get_string(component),64))) ||
           !positive_integer(mode_id) || index>=4 || !number(w)) return false;
        double value=json_object_get_double(w);
        if(value<=0 || value>1) return false;
        if(i==selected) {
            if(strcmp(offer,json_object_get_string(id)) || strcmp(mode,modes[index])) return false;
            if(get(event,"component_sha256") && (!component || strcmp(str(event,"component_sha256"),json_object_get_string(component)))) return false;
            weight=value;
        }
        sum+=value;
    }
    double draw=(double)(strtoull(rng,NULL,16)>>11)*0x1.0p-53*sum;
    int i=0;
    for(;i+1<opportunities;i++) {
        double value=json_object_get_double(json_object_array_get_idx(json_object_array_get_idx(options,(size_t)i),3));
        if(draw<value) break;
        draw-=value;
    }
    return i==selected && fabs(weight/sum-probability)<1e-12;
}

static int finish_lease_write(sqlite3 *db,bool transaction,int status)
{
    if(!transaction) return status;
    if(status==204 || status==412) {
        if(sqlite3_exec(db,"COMMIT",NULL,NULL,NULL)==SQLITE_OK) return status;
        status=503;
    }
    sqlite3_exec(db,"ROLLBACK",NULL,NULL,NULL);
    return status;
}

static int store_lease_transition(sqlite3 *db,const HhPeer *p,sqlite3_stmt *write,
                                  const char *id,int64_t now,int64_t previous,bool budgeted,int64_t relay_started)
{
    bool transaction=!sqlite3_get_autocommit(db);
    const bool study=strcmp(p->cohort,p->context)!=0;
    if(!write) return finish_lease_write(db,transaction,503);
    if(!transaction && (study || budgeted)) {
        if(sqlite3_exec(db,"BEGIN IMMEDIATE",NULL,NULL,NULL)!=SQLITE_OK) {sqlite3_finalize(write);return 503;}
        transaction=true;
    }
    bool ok=apply(write) && sqlite3_changes(db)==1;
    if(ok && study) {
        char last[32]="null",detail[192];
        if(previous) snprintf(last,sizeof last,"%" PRId64,previous);
        const char *quote=*p->inbox?"\"":"";
        int bytes=snprintf(detail,sizeof detail,
            "{\"schema\":\"hh-lease/1\",\"receiver_epoch\":%s%s%s,\"previous_expires_at\":%s,\"expires_at\":%" PRId64 "}",
            quote,*p->inbox?p->inbox:"null",quote,last,now+HH_LEASE_SECONDS);
        ok=bytes>=0 && (size_t)bytes<sizeof detail &&
            apply(statement(db,"INSERT INTO evidence.hh_events(scope,kind,id,at,source,target,generation,offer_id,detail) "
                "SELECT scope,?,id,?,source,target,generation,offer_id,? FROM attempts WHERE id=?",
                "slss",previous?"lease_renewed":"lease_granted",now,detail,id)) && sqlite3_changes(db)==1;
    }
    if(ok && budgeted) {
        RelayLeaseWork prior={0};
        ok=!previous || relay_lease_work(db,id,&prior);
        if(ok) {
            FamilyWork work={.relay=relay_elapsed(relay_started),.elapsed=-1,.scoring=-1,.control=-1,.training=-1,.worker_charge=-1};
            const bool pooled=!previous || prior.pooled;
            const char *phase=!previous?"reservation-v2":pooled?"renewal-v2":"renewal";
            ok=(pooled || charge_family_work(db,id,work.relay>0?work.relay:0,0)) &&
                record_family_work(db,id,phase,now,&work) && sqlite3_changes(db)==1;
        }
    }
    return finish_lease_write(db,transaction,ok?204:503);
}

int hh_archive_event(sqlite3 *db,const HhPeer *p,json_object *event,bool done)
{
    const int64_t relay_started=p->family_limit_ns?relay_cpu_ns():-1;
    const char *id=str(event,"attempt_id"),*offer=str(event,"offer_id"),*mode=str(event,"mode");
    const char *schema=done?"hh-outcome/2":"hh-attempt/2";
    if(!uuid(id) || !hex(offer,64) || known(mode,modes,4)<0 || (strcmp(p->mode,"all") && strcmp(p->mode,"placebo") && strcmp(p->mode,mode)) ||
       strcmp(str(event,"schema"),schema) || !keys(event,done?
         " schema attempt_id offer_id mode outcome incompatibility candidate_id eligible elapsed_cost_ns preparation_cpu_ns margin_cents development local_parent local_parent_kind component_sha256 component_role ":
         " schema attempt_id offer_id mode selector propensity opportunities decision component_sha256 component_role ")) return 422;
    const char *role=str(event,"component_role"),*part=str(event,"component_sha256");
    json_object *preparation=get(event,"preparation_cpu_ns");
    if(preparation && (p->cost_version!=3 || !positive_integer(preparation) || json_object_get_uint64(preparation)>INT64_MAX)) return 422;
    if(p->negotiated && !strcmp(mode,"component") && (!*role || !*part)) return 422;
    if((get(event,"component_role") || get(event,"component_sha256")) &&
       (strcmp(mode,"component") || !component_role_valid(role) || !hex(part,64))) return 422;
    json_object *d=get(event,"development");
    const char *state=str(event,"outcome"),*candidate=str(event,"candidate_id");
    if(done && ((!strcmp(state,"placebo") && strcmp(p->mode,"placebo")) ||
       (!strcmp(p->mode,"placebo") && strcmp(state,"placebo") && strcmp(state,"abandoned")))) return 422;
    const char *reason=str(event,"incompatibility");
    if(*reason && (strcmp(state,"incompatible") ||
       (strcmp(reason,"subtree_grammar_or_units") && strcmp(reason,"observation_mask_or_profile")))) return 422;
    double probability=json_object_get_double(get(event,"propensity"));
    int opportunities=json_object_get_int(get(event,"opportunities"));
    if(!done && ((!number(get(event,"propensity")) || probability<=0 || probability>1) || !positive_integer(get(event,"opportunities")) ||
       opportunities<1 || opportunities>4096 || strcmp(str(event,"selector"),p->selector) ||
       !valid_decision(event,opportunities,offer,mode,probability))) return 422;
    if(done && (known(state,outcomes,sizeof outcomes/sizeof *outcomes)<0 || (get(event,"candidate_id") && !hex(candidate,64)) ||
                !json_object_is_type(get(event,"eligible"),json_type_boolean) || (!positive_integer(get(event,"elapsed_cost_ns")) && (strcmp(state,"abandoned") || get(event,"elapsed_cost_ns"))) ||
                (get(event,"margin_cents") && !json_object_is_type(get(event,"margin_cents"),json_type_int)) ||
                (d && !valid_development(p,d,false)))) return 422;
    const char *local=str(event,"local_parent"),*kind=str(event,"local_parent_kind");
    if((get(event,"local_parent") || get(event,"local_parent_kind")) &&
       (!done || strcmp(mode,"component") || !*candidate || !hex(local,64) || !strcmp(local,candidate) ||
        (strcmp(kind,"executable_risk_sha256") && (p->index!=0 || strcmp(kind,"aq_descriptor_sha256"))))) return 422;
    const char *body=json_object_to_json_string_ext(event,JSON_C_TO_STRING_PLAIN);
    char proof[65]={0};
    if(done) {
        size_t size=strlen(body)+103;
        char *message=malloc(size);
        if(!message) return 503;
        int bytes=snprintf(message,size,"%s%s%d%s",p->scope,p->generation,p->index,body);
        unsigned char hash[SHA256_DIGEST_LENGTH];
        if(bytes<=0 || (size_t)bytes>=size) {free(message);return 503;}
        SHA256((const unsigned char *)message,(size_t)bytes,hash);free(message);
        for(size_t i=0;i<sizeof hash;i++) snprintf(proof+2*i,3,"%02x",hash[i]);
    }
    sqlite3_stmt *old=statement(db,"SELECT scope,target,generation,offer_id,mode,body,reservation,finished,expires,outcome,forecast FROM attempts WHERE id=?","s",id);
    if(!old) return 503;
    int rc=sqlite3_step(old);bool exists=rc==SQLITE_ROW;
    int64_t stored_forecast=-1;
    if(exists) {
        if(sqlite3_column_type(old,10)==SQLITE_INTEGER) stored_forecast=sqlite3_column_int64(old,10);
        bool same=!strcmp((const char *)sqlite3_column_text(old,0),p->scope) && sqlite3_column_int(old,1)==p->index &&
            !strcmp((const char *)sqlite3_column_text(old,2),p->generation) && !strcmp((const char *)sqlite3_column_text(old,3),offer) &&
            !strcmp((const char *)sqlite3_column_text(old,4),mode);
        const char *previous=(const char *)sqlite3_column_text(old,done?5:6);
        bool finished=sqlite3_column_type(old,7)!=SQLITE_NULL;
        const char *old_state=(const char *)sqlite3_column_text(old,9);
        const int64_t previous_expiry=sqlite3_column_int64(old,8),checked_at=time(NULL);
        bool expired=finished ? old_state && !strcmp(old_state,"expired") : previous_expiry<=checked_at;
        if(!same || expired || (!done && finished) || previous) {
            int status=!same ? 422 : expired || (!done && finished) ? 410 :
                previous && !strcmp(previous,body) ? 204 : 422;
            sqlite3_finalize(old);
            if(status==204 && !done) {
                if(checked_at<0) return 503;
                if(checked_at+HH_LEASE_SECONDS<=previous_expiry) return 204;
                sqlite3_stmt *renew=statement(db,"UPDATE attempts SET expires=? WHERE id=? AND finished IS NULL AND expires=?",
                                               "lsl",checked_at+HH_LEASE_SECONDS,id,previous_expiry);
                return store_lease_transition(db,p,renew,id,checked_at,previous_expiry,stored_forecast>=0,relay_started);
            }
            return status;
        }
    }
    sqlite3_finalize(old);
    if(!exists && rc!=SQLITE_DONE) return 503;
    if(!exists) {
        sqlite3_stmt *retired=statement(db,"SELECT digest FROM compact_receipts WHERE id=?","s",id);
        if(!retired) return 503;
        rc=sqlite3_step(retired);
        bool same=rc==SQLITE_ROW && done && !strcmp(proof,(const char *)sqlite3_column_text(retired,0));
        sqlite3_finalize(retired);
        if(rc==SQLITE_ROW) return same?204:410;
        if(rc!=SQLITE_DONE) return 503;
        if(done) return 410;
    }
    bool reuse=!done && !strcmp(mode,"reuse");
    const bool fleet_reuse=reuse && live_fleet_reuse(p);
    if(reuse && !fleet_reuse) {
        int allowed=qualified_adapter(db,p,offer,!strcmp(p->context,p->cohort),NULL);
        if(allowed!=1) return allowed<0?503:422;
    }
    if(!done && !writer_room(db)) return 429;
    sqlite3_stmt *q=statement(db,"SELECT source,strategy_id,body,created,family,margin FROM offers WHERE id=? AND scope=?","ss",offer,p->scope);
    if(!q) return 503;
    rc=sqlite3_step(q);
    if(rc!=SQLITE_ROW) {sqlite3_finalize(q);return rc==SQLITE_DONE?410:503;}
    int src=sqlite3_column_int(q,0);
    char family[96];snprintf(family,sizeof family,"%s",sqlite3_column_text(q,4));
    char donor[65];snprintf(donor,sizeof donor,"%s",sqlite3_column_text(q,1));
    json_object *packet=(done && d) || *role || reuse?parse_offer((const char *)sqlite3_column_text(q,2)):NULL;
    int64_t created=sqlite3_column_int64(q,3),now=time(NULL),donor_margin=sqlite3_column_int64(q,5);
    sqlite3_finalize(q);
    if(reuse && !qualified_development_evidence(p,packet)) {json_object_put(packet);return 422;}
    if(fleet_reuse) {
        const int allowed=qualified_adapter(db,p,offer,true,packet);
        if(allowed!=1) {json_object_put(packet);return allowed<0?503:422;}
    }
    if(reuse && !*role) {json_object_put(packet);packet=NULL;}
    if(*role) {
        char expected[65];
        if(!packet || !component_key(p,packet,role,expected) || strcmp(part,expected)) {json_object_put(packet);return 422;}
        int units;
        if(!done && strchr(role,':') && !hh_expression_units(component_value(packet,role),0,&units)) {
            json_object_put(packet);return 422;
        }
        if(!done) {json_object_put(packet);packet=NULL;}
    }
    if(!(p->edge_mask & (hh_edge((unsigned)src,(unsigned)p->index))) || src==p->index || (!done && now>=created+HH_OFFER_TTL)) {json_object_put(packet);return 410;}
    if(!done) {
        if(sqlite3_exec(db,"BEGIN IMMEDIATE",NULL,NULL,NULL)!=SQLITE_OK) return 503;
        sqlite3_stmt *concurrent=statement(db,"SELECT scope=? AND target=? AND generation=? AND offer_id=? AND mode=? AND reservation=?,"
            "finished IS NULL AND expires>? FROM attempts WHERE id=?","sissssls",p->scope,p->index,p->generation,offer,mode,body,now,id);
        int found=concurrent?sqlite3_step(concurrent):SQLITE_ERROR;
        int repeat=found==SQLITE_ROW?(!sqlite3_column_int(concurrent,0)?422:sqlite3_column_int(concurrent,1)?204:410):503;
        sqlite3_finalize(concurrent);
        if(found!=SQLITE_DONE) return finish_lease_write(db,true,repeat);
        if(scalar(statement(db,"SELECT count(*) FROM receipts WHERE offer_id=? AND target=? AND generation=?","sis",offer,p->index,p->generation))<1)
            return finish_lease_write(db,true,429);
        int cooled=scalar(statement(db,"SELECT EXISTS(SELECT 1 FROM transfer_stalls WHERE scope=? AND source=? AND target=? AND receiver=? "
            "AND family=? AND mode=? AND until_at>? AND donor_margin>=?)","siisssll",p->scope,src,p->index,p->binary,family,mode,now,donor_margin));
        if(cooled) return finish_lease_write(db,true,cooled<0?503:423);
        static const int quota[]={1,4,2,1};
        char identity[261],budget[65];unsigned char hash[SHA256_DIGEST_LENGTH];
        int n=snprintf(identity,sizeof identity,"%s:%s:%s:%s",p->context,p->cohort,p->binary,p->labels);
        if(n<=0 || (size_t)n>=sizeof identity) return finish_lease_write(db,true,503);
        SHA256((const unsigned char *)identity,(size_t)n,hash);
        for(size_t i=0;i<sizeof hash;i++) snprintf(budget+i*2,3,"%02x",hash[i]);
        int count=scalar(statement(db,"SELECT coalesce(max(used),0) FROM semantic_quota WHERE budget=? AND target=? AND mode=? AND donor_id=?",
                                   "siss",budget,p->index,mode,donor));
        if(count>=0 && count<(int)quota[known(mode,modes,4)]) {
            int legacy=scalar(statement(db,"SELECT count(*) FROM attempts WHERE budget IS NULL AND offer_id=? AND target=? AND generation=? AND mode=? AND "
                "((finished IS NOT NULL AND outcome NOT IN('expired','abandoned')) OR (finished IS NULL AND expires>?))",
                "sissl",offer,p->index,p->generation,mode,now));
            count=legacy<0?-1:count+legacy;
        }
        if(count<0) return finish_lease_write(db,true,503);
        if(count>=quota[known(mode,modes,4)]) return finish_lease_write(db,true,410);
        ReceiverWork work;
        int64_t forecast=p->family_limit_ns?work_forecast(db,p,family,mode,&work):0;
        if(forecast<0) return finish_lease_write(db,true,503);
        if(p->family_limit_ns && !forecast) {
            bool counted=apply(statement(db,"INSERT INTO family_work VALUES(?,?,?,?,0,0,0,0,1) "
                "ON CONFLICT DO UPDATE SET denied=denied+1","siss",p->scope,p->index,family,mode)) &&
                record_receiver_admission(db,p,&work,id,now,false);
            return finish_lease_write(db,true,counted?412:503);
        }
        sqlite3_stmt *reserve=statement(db,"INSERT INTO attempts(id,scope,target,generation,source,offer_id,donor_id,mode,reserved,selector,propensity,opportunities,reservation,expires,budget,family,forecast) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            "ssisissslsdislssl",id,p->scope,p->index,p->generation,src,offer,donor,mode,now,str(event,"selector"),probability,opportunities,body,now+HH_LEASE_SECONDS,budget,family,forecast);
        if(reserve && !p->family_limit_ns) sqlite3_bind_null(reserve,17);
        if(reserve && p->receiver_total_ns && !record_receiver_admission(db,p,&work,id,now,true)) {
            sqlite3_finalize(reserve);
            return finish_lease_write(db,true,503);
        }
        return store_lease_transition(db,p,reserve,id,now,0,p->family_limit_ns>0,relay_started);
    }
    const char *f=NULL;
    if(!strcmp(mode,"exact") && (!strcmp(state,"evaluated") || !strcmp(state,"trained") || !strcmp(state,"retained"))) {
        f=fidelity(get(packet,"development"),d,true);
        if(!strcmp(f,"matched") && (!*candidate || strcmp(candidate,donor) ||
           json_object_get_boolean(get(event,"eligible"))!=(!strcmp(str(packet,"archive"),"elite")))) f="diverged";
    }
    const char *qualification=f;
    if((!hh_lstm_worker((unsigned)p->index) || !hh_lstm_worker((unsigned)src)) && f && !strcmp(f,"uncomparable")) {
        qualification=fidelity(get(packet,"development"),d,false);
        if(!strcmp(qualification,"matched") && (!*candidate || strcmp(candidate,donor) ||
           json_object_get_boolean(get(event,"eligible"))!=(!strcmp(str(packet,"archive"),"elite")))) qualification="diverged";
    }
    bool registered=qualification && strcmp(qualification,"uncomparable") && *p->binary && *p->labels && packet &&
        !strcmp(str(get(packet,"development"),"label_profile"),p->labels) && !strcmp(str(d,"label_profile"),p->labels);
    FamilyWork work={.relay=-1,.elapsed=observed_cost(event,"elapsed_cost_ns"),.scoring=observed_cost(d,"scoring_cpu_ns"),
        .control=observed_cost(d,"control_cpu_ns"),.training=observed_cost(d,"training_share_wall_ns"),.outcome=state,
        .model_cpu=observed_cost(d,"training_host_cpu_ns"),.model_gpu=observed_cost(d,"training_gpu_stream_ns"),
        .preparation_cpu=observed_cost(event,"preparation_cpu_ns")};
    const int64_t elapsed=work.elapsed>=0?work.elapsed:0;
    const int64_t scoring=work.scoring>0?work.scoring:0,control=work.control>0?work.control:0;
    if(control>INT64_MAX-scoring) {json_object_put(packet);return 422;}
    const int64_t cpu=scoring+control;
    const int64_t effort=largest_clock(elapsed,cpu,work.training);
    const bool abandoned=!strcmp(state,"abandoned"),budgeted=stored_forecast>=0;
    work.worker_charge=abandoned?stored_forecast:effort;
    double utility=NAN;
    json_object *donated=get(packet,"development");
    if(donated && d && (!strcmp(state,"evaluated") || !strcmp(state,"retained") || !strcmp(state,"trained")) &&
       (!strcmp(mode,"variation") || !strcmp(mode,"component")) &&
       json_object_get_boolean(get(donated,"complete")) && json_object_get_boolean(get(d,"complete"))) {
        const char *const axes[]={"profit_deficit_ppm","trade_deficit_ppm","drawdown_excess_ppm"};
        double delta[3];bool comparable=true;
        for(unsigned k=0;k<3;k++) {
            if(!get(donated,axes[k]) || !get(d,axes[k])) {comparable=false;break;}
            delta[k]=(json_object_get_double(get(donated,axes[k]))-json_object_get_double(get(d,axes[k])))/1e6;
        }
        if(comparable) utility=tanh(delta[2]<0?delta[2]:delta[0]+delta[1]+delta[2])/
            (p->cost_version==3?1.0:1.0+log1p((double)effort*1e-9));
    }
    json_object_put(packet);
    bool track_stall=isfinite(utility);
    const bool transaction=registered || track_stall || budgeted;
    if(transaction && sqlite3_exec(db,"BEGIN IMMEDIATE",NULL,NULL,NULL)!=SQLITE_OK) return 503;
    sqlite3_stmt *update=statement(db,"UPDATE attempts SET finished=?,candidate_id=?,outcome=?,eligible=?,elapsed_cost_ns=?,fidelity=?,body=?,margin=?,outcome_digest=?,utility=?,local_parent=?,local_parent_kind=? WHERE id=? AND finished IS NULL",
        "lssilsslsdsss",now,*candidate?candidate:NULL,state,json_object_get_boolean(get(event,"eligible"))?1:0,
        elapsed,f,body,(int64_t)json_object_get_int64(get(event,"margin_cents")),proof,utility,*local?local:NULL,*kind?kind:NULL,id);
    if(update && !get(event,"margin_cents")) sqlite3_bind_null(update,8);
    if(update && !isfinite(utility)) sqlite3_bind_null(update,10);
    bool ok=apply(update);
    if(ok && !sqlite3_changes(db)) {
        sqlite3_stmt *saved=statement(db,"SELECT outcome_digest FROM attempts WHERE id=?","s",id);
        int previous=saved?sqlite3_step(saved):SQLITE_ERROR;
        const char *digest=previous==SQLITE_ROW?(const char *)sqlite3_column_text(saved,0):NULL;
        bool same=digest && !strcmp(digest,proof);
        sqlite3_finalize(saved);
        if(transaction) sqlite3_exec(db,"ROLLBACK",NULL,NULL,NULL);
        return previous==SQLITE_ROW?(same?204:410):503;
    }
    if(!transaction) return ok?204:503;
    if(ok && track_stall) {
        if(utility>0) ok=apply(statement(db,"DELETE FROM transfer_stalls WHERE scope=? AND source=? AND target=? AND receiver=? AND family=? AND mode=?",
                                        "siisss",p->scope,src,p->index,p->binary,family,mode));
        else ok=apply(statement(db,"INSERT INTO transfer_stalls VALUES(?,?,?,?,?,?,1,?,0) ON CONFLICT DO UPDATE SET "
              "streak=CASE WHEN excluded.donor_margin>donor_margin OR (until_at>0 AND until_at<=?) THEN 1 ELSE min(3,streak+1) END,"
              "until_at=CASE WHEN excluded.donor_margin>donor_margin OR (until_at>0 AND until_at<=?) THEN 0 WHEN streak>=2 THEN ? ELSE 0 END,"
              "donor_margin=excluded.donor_margin","siisssllll",p->scope,src,p->index,p->binary,family,mode,donor_margin,now,now,now+(int64_t)300));
    }
    if(ok && registered) ok=apply(statement(db,"INSERT INTO adapter_fidelity SELECT ?,source,?,binary,?,?,?,? FROM offers WHERE id=? AND binary<>'' "
        "ON CONFLICT DO UPDATE SET matched=matched+excluded.matched,diverged=diverged+excluded.diverged",
        "sissiis",p->context,p->index,p->binary,p->labels,!strcmp(qualification,"matched"),!strcmp(qualification,"diverged"),offer));
    if(ok && registered) ok=apply(statement(db,"INSERT INTO fidelity_witness SELECT scope,strategy_id,source,?,binary,?,?,?,? FROM offers WHERE id=? AND binary<>'' "
        "ON CONFLICT DO UPDATE SET matched=matched+excluded.matched,diverged=diverged+excluded.diverged",
        "issiis",p->index,p->binary,p->labels,!strcmp(qualification,"matched"),!strcmp(qualification,"diverged"),offer));
    if(ok && budgeted) {
        RelayLeaseWork prior;
        ok=relay_lease_work(db,id,&prior);
        if(ok) {
            work.relay=relay_elapsed(relay_started);
            const int64_t relay=work.relay>0?work.relay:0;
            const int64_t base=abandoned?stored_forecast:elapsed;
            int64_t charge=base;
            if(p->cost_version==3) {
                ok=settle_resources(db,p,id,&work,prior.cpu,stored_forecast,abandoned);
            } else if(prior.pooled) {
                ok=prior.cpu<=INT64_MAX-relay && cpu<=INT64_MAX-prior.cpu-relay;
                if(ok) charge=largest_clock(base,cpu+prior.cpu+relay,work.training);
            } else {
                charge=abandoned?base:effort;
                ok=relay<=INT64_MAX-charge;
                if(ok) charge+=relay;
            }
            if(ok && p->cost_version!=3) ok=charge_family_work(db,id,charge-base,abandoned?0:charge-base);
            if(ok) ok=record_family_work(db,id,"settlement",now,&work) && sqlite3_changes(db)==1 && update_selector_work(db,id,&work);
        }
    }
    if(ok && sqlite3_exec(db,"COMMIT",NULL,NULL,NULL)==SQLITE_OK) return 204;
    sqlite3_exec(db,"ROLLBACK",NULL,NULL,NULL);return 503;
}
int hh_archive_rejection(sqlite3 *db,const HhPeer *p,json_object *event,int status)
{
    const char *id=str(event,"attempt_id");
    if(!uuid(id) || strcmp(str(event,"schema"),"hh-outcome/2") || strcmp(p->cohort,p->context)==0) return status;
    const char *body=json_object_to_json_string_ext(event,JSON_C_TO_STRING_PLAIN);
    unsigned char hash[SHA256_DIGEST_LENGTH];char proof[65];
    SHA256((const unsigned char *)body,strlen(body),hash);
    for(size_t i=0;i<sizeof hash;i++) snprintf(proof+2*i,3,"%02x",hash[i]);
    return apply(statement(db,"INSERT OR IGNORE INTO evidence.rejections VALUES(?,?,?,?,?,?,?,?)","sisssisl",
        p->scope,p->index,p->generation,id,proof,status,body,(int64_t)time(NULL)))?status:503;
}
static bool local_credit(sqlite3 *db,const HhPeer *p,json_object *row,const char *native)
{
    sqlite3_stmt *carriers=statement(db,"SELECT attempt,depth,weight FROM evidence.local_carriers WHERE scope=? AND target=? AND generation=? AND native_id=? AND depth>0",
                                      "siss",p->scope,p->index,p->generation,native);
    if(!carriers) return false;
    int rc;
    bool ok=true;
    while(ok && (rc=sqlite3_step(carriers))==SQLITE_ROW) {
        const char *attempt=(const char *)sqlite3_column_text(carriers,0);
        sqlite3_stmt *origin=statement(db,"SELECT a.source,e.generation,a.mode,e.detail,a.offer_id FROM evidence.study_attempts a "
            "JOIN evidence.hh_events e ON e.scope=a.scope AND e.offer_id=a.offer_id AND e.kind='offered' WHERE a.id=? AND a.scope=? AND a.target=? AND a.generation=?",
            "ssis",attempt,p->scope,p->index,p->generation);
        int ready=origin?sqlite3_step(origin):SQLITE_ERROR;
        if(ready!=SQLITE_ROW) {sqlite3_finalize(origin);ok=ready==SQLITE_DONE;continue;}
        const char *mode=(const char *)sqlite3_column_text(origin,2);
        json_object *donor=parse_offer((const char *)sqlite3_column_text(origin,3)),*dev=get(donor,"development"),*desc=get(donor,"strategy");
        bool retained=json_object_get_boolean(get(dev,"complete")) && *p->labels && !strcmp(p->labels,str(dev,"label_profile"));
        if(retained && !strcmp(mode,"component")) {
            sqlite3_stmt *ticket=statement(db,"SELECT detail FROM evidence.hh_events WHERE scope=? AND offer_id=? AND kind='reserved' AND id=?",
                                          "sss",p->scope,(const char *)sqlite3_column_text(origin,4),attempt);
            int found=ticket?sqlite3_step(ticket):SQLITE_ERROR;
            json_object *reservation=found==SQLITE_ROW?parse_offer((const char *)sqlite3_column_text(ticket,0)):NULL;
            const char *role=str(reservation,"component_role");
            json_object *part=component_value(donor,role);
            const char *side=!strncmp(role,"entry",5)?"entry":"exit";
            json_object *rule=get(get(row,"descriptor"),side);
            retained=part && (strchr(role,':')?contains_part(get(get(rule,"signal"),"expression"),part,0):json_object_equal(rule,part));
            json_object_put(reservation);sqlite3_finalize(ticket);
            if(found!=SQLITE_ROW) ok=false;
        }
        if(retained) {
            int source=sqlite3_column_int(origin,0),depth=sqlite3_column_int(carriers,1);
            double weight=sqlite3_column_double(carriers,2);
            const char *generation=(const char *)sqlite3_column_text(origin,1);
            char family[112];snprintf(family,sizeof family,"%c:%s:%s:%s",!strcmp(str(donor,"archive"),"elite")?'E':'F',
                str(desc,"direction"),str(get(desc,"entry"),"kind"),str(get(desc,"exit"),"kind"));
            double baseline=json_object_get_double(get(donor,"margin_cents"));
            double gain=tanh(((double)json_object_get_int64(get(row,"margin_cents"))-baseline)/fmax(100.,fabs(baseline)));
            ok=apply(statement(db,"INSERT OR IGNORE INTO evidence.local_credit VALUES(?,?,?,?,?,?,?,?)","sisssidd",
                               p->scope,p->index,p->generation,native,attempt,depth,weight,weight*gain));
            if(ok && sqlite3_changes(db)==1)
                ok=apply(statement(db,"INSERT INTO ancestral_gain VALUES(?,?,?,?,?,?,?,?) ON CONFLICT DO UPDATE SET weight=weight+excluded.weight,gain=gain+excluded.gain",
                    "sissisdd",p->scope,source,generation,family,p->index,mode,weight,weight*gain)) &&
                   apply(statement(db,"UPDATE source_feedback SET revision=(SELECT max(revision)+1 FROM source_feedback) WHERE scope=? AND source=? AND generation=? AND family=? AND target=? AND mode=?",
                    "sissis",p->scope,source,generation,family,p->index,mode));
        }
        json_object_put(donor);sqlite3_finalize(origin);
    }
    sqlite3_finalize(carriers);return ok && rc==SQLITE_DONE;
}
static bool inherit_local(sqlite3 *db,const HhPeer *p,const char *child,const char *parent,double decay)
{
    if(!*parent || !strcmp(child,parent)) return true;
    return apply(statement(db,"INSERT INTO evidence.local_carriers SELECT scope,target,generation,?,attempt,depth+1,weight*? "
        "FROM evidence.local_carriers WHERE scope=? AND target=? AND generation=? AND native_id=? AND depth<8 "
        "ON CONFLICT DO UPDATE SET depth=min(depth,excluded.depth),weight=max(weight,excluded.weight)",
        "sdsiss",child,decay,p->scope,p->index,p->generation,parent));
}
static bool lineage_event_id(const char *event)
{
    return strspn(event,"0123456789abcdef")==64 && event[64]==':' && event[65]>='1' && event[65]<='9' &&
           strlen(event+65)<=20 && strspn(event+65,"0123456789")==strlen(event+65);
}

static bool valid_lstm_telemetry(const HhPeer *p,json_object *row,bool full)
{
    json_object *value=get(row,"observation"),*units=get(value,"original_units");
    const char *event=str(value,"event"),*epoch=str(value,"epoch");
    if(!hh_lstm_worker((unsigned)p->index) || strncmp(event,hh_worker_name((unsigned)p->index),5) || (!full && !keys(row," event event_id unix_ns observation ")) ||
       !lineage_event_id(str(row,"event_id")) || !positive_integer(get(row,"unix_ns")) ||
       json_object_get_int64(get(row,"unix_ns"))<=0 ||
       !strcmp(p->cohort,p->context) || strcmp(str(value,"schema"),MGEN_LSTM_TELEMETRY_SCHEMA) ||
       strcmp(str(value,"run_id"),p->generation) || strcmp(str(value,"evaluation_context_id"),p->context) ||
       !hex(str(value,"manifest_digest"),64) || !hex(str(value,"worker_binary_sha256"),64) ||
       !*epoch || strlen(epoch)>=120 || !positive_integer(get(value,"window")) ||
       json_object_get_int64(get(value,"window"))<=0 || !positive_integer(get(value,"model_step")) ||
       !keys(units," profit drawdown closed_trades global_drawdown ") ||
       strcmp(str(units,"profit"),"usd") || strcmp(str(units,"drawdown"),"percent") ||
       strcmp(str(units,"closed_trades"),"count") || strcmp(str(units,"global_drawdown"),"percent")) return false;
    if(!strcmp(event+5,"_generation_milestone"))
        return p->index==2 && positive_integer(get(value,"development_evaluated"));
    if(strcmp(str(value,"accuracy_space"),"normalized_asinh") || !*str(value,"target_version") ||
       !positive_integer(get(value,"budget")) || !json_object_is_type(get(value,"all"),json_type_object)) return false;
    if(!strcmp(event+5,"_development_window")) return json_object_is_type(get(value,"lanes"),json_type_object);
    return !strcmp(event+5,"_cold_start_milestone") && json_object_is_type(get(value,"initial_choices"),json_type_object);
}

static int archive_development_outcome(sqlite3_stmt *insert,const HhPeer *p,json_object *row,int64_t batch,int index)
{
    json_object *record=get(row,"observation"),*outcome=get(record,"outcome");
    const char *source=str(record,"source"),*decision=str(record,"local_decision");
    const char *evaluation=str(record,"evaluation_key"),*binary=str(record,"worker_binary_sha256");
    const char *labels=str(outcome,"label_profile");
    const char *event=str(row,"event_id");
    json_object *from=get(outcome,"observed_from"),*until=get(outcome,"observed_until");
    char computed[65];
    bool blocked=!strcmp(decision,"blocked");
    if(!keys(record," schema data_role projection evaluation_key manifest_digest worker_binary_sha256 source local_decision reusable_learning_mask outcome cpu_ns wall_ns ") ||
       strcmp(str(record,"schema"),"mgen-outcome/1") || strcmp(str(record,"data_role"),"development") ||
       strcmp(str(record,"projection"),"native-development/1") || !hex(str(record,"manifest_digest"),64) ||
       !lineage_event_id(event) ||
       !hex(binary,64) || !hex(labels,64) ||
       (strcmp(source,"exact_new") && strcmp(source,"exact_reuse") && strcmp(source,"label_import")) ||
       (!blocked && strcmp(decision,"passed") && strcmp(decision,"unobserved")) ||
       (get(record,"cpu_ns") && !positive_integer(get(record,"cpu_ns"))) ||
       (get(record,"wall_ns") && !positive_integer(get(record,"wall_ns"))) ||
       !mgen_context_evaluation_key(p->context,str(row,"strategy_id"),computed) || strcmp(computed,evaluation) ||
       !from || !until || !valid_development(p,outcome,blocked) ||
       !hh_development_learning_mask_matches(outcome,true,get(record,"reusable_learning_mask"))) return 422;
    const char *body=json_object_to_json_string_ext(outcome,JSON_C_TO_STRING_PLAIN);
    char digest[65];
    if(!body || !mgen_context_key(body,strlen(body),digest)) return 503;
    return insert_row(insert,"ssssllssisliss",
        p->context,evaluation,labels,binary,json_object_get_int64(from),json_object_get_int64(until),digest,
        p->scope,p->index,p->generation,batch,index,source,event)?204:503;
}

static bool prune_live_development(sqlite3 *db,int64_t now,int limit)
{
    return apply(statement(db,"DELETE FROM evidence.live_development_batches WHERE (scope,target,generation,start) IN ("
        "SELECT scope,target,generation,start FROM evidence.live_development_batches WHERE expires<=? ORDER BY expires LIMIT ?)",
        "li",now,limit));
}

void hh_archive_prune_live(sqlite3 *db)
{
    if(db) prune_live_development(db,time(NULL),HH_LIVE_DEVELOPMENT_PRUNE);
}

static bool live_development_room(sqlite3 *db,int64_t now)
{
    if(!prune_live_development(db,now,HH_LIVE_DEVELOPMENT_INGEST_PRUNE)) return false;
    int pages=scalar(statement(db,"PRAGMA evidence.page_count",""));
    if(pages<0) return false;
    const int threshold=HH_LIVE_DEVELOPMENT_MAX_PAGES-HH_LIVE_DEVELOPMENT_RESERVE_PAGES;
    if(pages<=threshold) return true;
    for(;;) {
        int available=scalar(statement(db,"PRAGMA evidence.freelist_count",""));
        if(available<0) return false;
        if(pages-available<=threshold) return true;
        if(!apply(statement(db,"DELETE FROM evidence.live_development_batches WHERE (scope,target,generation,start) IN ("
            "SELECT scope,target,generation,start FROM evidence.live_development_batches ORDER BY expires LIMIT ?)",
            "i",HH_LIVE_DEVELOPMENT_INGEST_PRUNE)) || !sqlite3_changes(db)) return false;
    }
}

static int live_development_retry(sqlite3 *db,const HhPeer *p,int64_t first,int64_t end,const char *digest,const char *body)
{
    sqlite3_stmt *receipt=statement(db,"SELECT start,end,digest FROM evidence.live_development_receipts "
        "WHERE scope=? AND target=? AND generation=?","sis",p->scope,p->index,p->generation);
    const int rc=receipt?sqlite3_step(receipt):SQLITE_ERROR;
    int status=rc==SQLITE_DONE?0:503;
    if(rc==SQLITE_ROW) {
        int64_t start=sqlite3_column_int64(receipt,0),next=sqlite3_column_int64(receipt,1);
        const char *previous=(const char *)sqlite3_column_text(receipt,2);
        if(first>=next) status=0;
        else if(first==start) status=end==next && previous && !strcmp(previous,digest)?204:422;
        else if(end>start) status=422;
        else {
            sqlite3_stmt *batch=statement(db,"SELECT body=? AND end=? FROM evidence.local_operations "
                "WHERE scope=? AND target=? AND generation=? AND start=?","slsisl",body,end,p->scope,p->index,p->generation,first);
            int found=batch?sqlite3_step(batch):SQLITE_ERROR;
            status=found==SQLITE_DONE || (found==SQLITE_ROW && sqlite3_column_int(batch,0))?204:found==SQLITE_ROW?422:503;
            sqlite3_finalize(batch);
        }
    }
    sqlite3_finalize(receipt);
    return status;
}

static bool lineage_positive(json_object *row,const char *field)
{
    json_object *value=get(row,field);
    const uint64_t n=json_object_get_uint64(value);
    return positive_integer(value) && n>0 && n<=INT64_MAX;
}

static bool same_process_lineage_id(const char *id,const char *process,int64_t limit,bool exact)
{
    if(!lineage_event_id(id) || strncmp(id,process,64)) return false;
    const char *digits=id+65;
    const uint64_t maximum=(uint64_t)limit;
    uint64_t result=0;
    for(;*digits;digits++) {
        unsigned digit=(unsigned)(*digits-'0');
        if(result>maximum/10 || (result==maximum/10 && digit>maximum%10)) return false;
        result=result*10+digit;
    }
    return !exact || result==maximum;
}

static int archive_executor_cost(sqlite3 *db,const HhPeer *p,json_object *row)
{
    const char *strategy=str(row,"strategy_id"),*kind=str(row,"event"),*bound=str(row,"hint_attempt");
    if(p->cost_version!=3 || !hex(strategy,64)) return 204;
    if(!strcmp(kind,"proposed") && *bound) {
        if(!uuid(bound)) return 422;
        return apply(statement(db,"INSERT INTO evidence.hint_executables SELECT ?,?,?,?,a.id FROM attempts a "
            "WHERE a.id=? AND a.scope=? AND a.target=? AND a.generation=? ON CONFLICT DO UPDATE SET "
            "attempt_id=CASE WHEN hint_executables.attempt_id=excluded.attempt_id THEN excluded.attempt_id ELSE '' END",
            "sissssis",p->scope,p->index,p->generation,strategy,bound,p->scope,p->index,p->generation))?204:503;
    }
    json_object *observed=get(row,"executor_cpu_ns");
    if(strcmp(kind,"verdict_consumed") || !observed) return 204;
    const char *work_id=str(row,"work_id");
    if(!hex(work_id,64) || !positive_integer(observed) || json_object_get_uint64(observed)>INT64_MAX) return 422;
    const int64_t cpu=json_object_get_int64(observed);
    sqlite3_stmt *q=statement(db,"SELECT attempt_id FROM evidence.hint_executables WHERE scope=? AND target=? AND generation=? AND strategy=?",
                                    "siss",p->scope,p->index,p->generation,strategy);
    if(!q) return 503;
    char attempt[37]={0};
    const int found=sqlite3_step(q);
    if(found==SQLITE_ROW) {
        const char *id=(const char *)sqlite3_column_text(q,0);
        if(id && uuid(id)) memcpy(attempt,id,sizeof attempt);
    }
    sqlite3_finalize(q);
    if(found!=SQLITE_DONE && found!=SQLITE_ROW) return 503;
    if(!*attempt) return 204;
    if(!apply(statement(db,"INSERT OR IGNORE INTO evidence.hint_executor_work VALUES(?,?,?,?,?,?)",
                    "sisssl",p->scope,p->index,p->generation,work_id,attempt,cpu))) return 503;
    if(!sqlite3_changes(db)) {
        const int known=scalar(statement(db,"SELECT count(*) FROM evidence.hint_executor_work WHERE scope=? AND target=? "
            "AND generation=? AND work_id=? AND attempt_id=? AND cpu_ns=?","sisssl",p->scope,p->index,p->generation,work_id,attempt,cpu));
        return known==1?204:known<0?503:409;
    }
    q=statement(db,"SELECT resources_ns,charge_ns,forecast_floor,base_ns FROM evidence.family_resource_work WHERE attempt_id=?","s",attempt);
    if(!q) return 503;
    const int settled=sqlite3_step(q);
    if(settled!=SQLITE_ROW) {sqlite3_finalize(q);return settled==SQLITE_DONE?204:503;}
    const int64_t old_resources=sqlite3_column_int64(q,0),old_charge=sqlite3_column_int64(q,1),
                  floor=sqlite3_column_int64(q,2);
    const bool measured=sqlite3_column_int64(q,3)==0;
    sqlite3_finalize(q);
    if(old_resources<0 || old_charge<0 || floor<0 || cpu>INT64_MAX-old_resources) return 503;
    const int64_t resources=old_resources+cpu,charge=resources>floor?resources:floor;
    if(charge<old_charge) return 409;
    const int64_t delta=charge-old_charge;
    if(!apply(statement(db,"UPDATE evidence.family_resource_work SET executor_cpu_ns=executor_cpu_ns+?,"
        "resources_ns=?,charge_ns=? WHERE attempt_id=?","llls",cpu,resources,charge,attempt))) return 503;
    if(!delta) return 204;
    const int total=scalar(statement(db,"SELECT count(*) FROM attempts WHERE id=?","s",attempt));
    if(total<0 || (total && (!charge_family_work(db,attempt,delta,measured?delta:0) ||
          (measured && !selector_resource_charge(db,attempt,0,delta))))) return 503;
    if(total && measured && !apply(statement(db,"UPDATE source_feedback SET revision=(SELECT coalesce(max(revision),0)+1 "
        "FROM source_feedback) WHERE (scope,source,generation,family,target,mode)=(SELECT a.scope,o.source,o.generation,"
        "(CASE WHEN o.archive='elite' THEN 'E:' ELSE 'F:' END)||o.family,a.target,a.mode FROM attempts a "
        "JOIN offers o ON o.id=a.offer_id WHERE a.id=?)","s",attempt))) return 503;
    return 204;
}

static int archive_lineage_row(sqlite3_stmt *insert,const HhPeer *p,json_object *row,json_object *previous,int64_t first,int index)
{
    const char *process=str(row,"process_instance_id"),*event_id=str(row,"event_id"),*kind=str(row,"event");
    const char *context=str(row,"evaluation_context_id"),*replica=str(row,"study_replica_id");
    const int64_t sequence=json_object_get_int64(get(row,"logical_sequence"));
    const int64_t at=json_object_get_int64(get(row,"unix_ns"));
    const char *invocation=str(row,"service_invocation"),*proposal=str(row,"proposal_id");
    if(!keys(row," schema event_id proposal_id replica_id engine_id generation evaluation_context_id strategy_id"
                 " strategy_key_kind event operator parent_id donor_id selection model result compiler_key"
                 " strategy_sha256 evaluation_key evaluator_attempt_id work_id unix_ns study_replica_id process_instance_id"
                 " service_invocation logical_sequence cycle trial attempt model_step observation descriptor margin_cents"
                 " eligible hint_attempt recovered_tail_bytes executor_cpu_ns ") ||
       strcmp(str(row,"schema"),"mgen-lineage/1") || strcmp(str(row,"engine_id"),hh_worker_name((unsigned)p->index)) ||
       strcmp(str(row,"generation"),p->generation) || (get(row,"evaluation_context_id") && strcmp(context,p->context)) ||
       !hex(process,64) || strcmp(str(row,"replica_id"),process) ||
       !*replica || strlen(replica)>256 || !*kind || strlen(kind)>64 || strspn(kind,"abcdefghijklmnopqrstuvwxyz0123456789_")!=strlen(kind) ||
       !lineage_positive(row,"unix_ns") || !lineage_positive(row,"logical_sequence") ||
       !same_process_lineage_id(event_id,process,sequence,true) ||
       (get(row,"proposal_id") && !same_process_lineage_id(proposal,process,sequence,false)) ||
       (get(row,"service_invocation") && !hex(invocation,32)) ||
       (get(row,"recovered_tail_bytes") && !lineage_positive(row,"recovered_tail_bytes"))) return 422;
    if(!strcmp(process,str(previous,"process_instance_id"))) {
        if(strcmp(replica,str(previous,"study_replica_id")) || strcmp(invocation,str(previous,"service_invocation"))
           || sequence<=json_object_get_int64(get(previous,"logical_sequence"))) return 409;
    } else {
        sqlite3 *db=sqlite3_db_handle(insert);
        if(!apply(statement(db,"INSERT OR IGNORE INTO evidence.lineage_processes VALUES(?,?,?,?,?,?)",
            "sissss",p->scope,p->index,p->generation,process,replica,invocation))) return 503;
        if(!sqlite3_changes(db)) {
            int same=scalar(statement(db,"SELECT count(*) FROM evidence.lineage_processes WHERE "
                "scope=? AND target=? AND generation=? AND process=? AND study_replica=? AND invocation=?",
                "sissss",p->scope,p->index,p->generation,process,replica,invocation));
            if(same!=1) return same<0?503:409;
            int64_t prior=amount(statement(db,"SELECT coalesce((SELECT sequence FROM evidence.lineage_event_index WHERE "
                "scope=? AND target=? AND generation=? AND process=? ORDER BY sequence DESC LIMIT 1),0)",
                "siss",p->scope,p->index,p->generation,process));
            if(prior<0) return 503;
            if(sequence<=prior) return 409;
        }
    }
    const char *body=json_object_to_json_string_ext(row,JSON_C_TO_STRING_PLAIN);
    char digest[65];
    if(!body || !mgen_context_key(body,strlen(body),digest) ||
       !insert_row(insert,"sisslslslis",p->scope,p->index,p->generation,process,sequence,event_id,at,kind,first,index,digest)) return 503;
    sqlite3 *db=sqlite3_db_handle(insert);
    return sqlite3_changes(db)==1?archive_executor_cost(db,p,row):409;
}

static bool training_row(json_object *row)
{
    return !strcmp(str(row,"event"),"training_applied") &&
        !strcmp(str(get(row,"observation"),"effect_protocol"),HH_TRAINING_EFFECT);
}

typedef struct { int64_t start;json_object *packet; } LineagePacket;

static json_object *training_lineage_event(sqlite3 *db,const HhPeer *p,const char *process,int64_t sequence,LineagePacket *cache)
{
    sqlite3_stmt *q=statement(db,"SELECT i.batch_start,i.row_index,CASE WHEN i.batch_start=? THEN NULL ELSE b.body END "
        "FROM evidence.lineage_event_index i JOIN evidence.local_operations b ON "
        "b.scope=i.scope AND b.target=i.target AND b.generation=i.generation AND b.start=i.batch_start "
        "WHERE i.scope=? AND i.target=? AND i.generation=? AND i.process=? AND i.sequence=?",
        "lsissl",cache->start,p->scope,p->index,p->generation,process,sequence);
    json_object *event=NULL;
    if(q && sqlite3_step(q)==SQLITE_ROW) {
        const int64_t start=sqlite3_column_int64(q,0);
        const int index=sqlite3_column_int(q,1);
        if(start!=cache->start) {
            const char *body=(const char *)sqlite3_column_text(q,2);
            json_object *packet=body?json_tokener_parse(body):NULL;
            json_object_put(cache->packet);
            cache->packet=packet;cache->start=start;
        }
        json_object *rows=get(cache->packet,"rows");
        if(json_object_is_type(rows,json_type_array) && index>=0)
            event=json_object_get(json_object_array_get_idx(rows,(size_t)index));
    }
    sqlite3_finalize(q);
    return event;
}

static bool valid_training_inputs(sqlite3 *db,const HhPeer *p,json_object *row,int64_t step)
{
    LineagePacket cache={.start=-1};
    const char *process=str(row,"process_instance_id");
    json_object *claim=get(row,"observation");
    const int64_t sequence=json_object_get_int64(get(row,"logical_sequence"));
    const int64_t intent_sequence=json_object_get_int64(get(claim,"training_intent"));
    if(!lineage_positive(claim,"training_intent") || intent_sequence>=sequence ||
       !positive_integer(get(claim,"training_wall_ns")) || !hex(str(claim,"examples_sha256"),64)) return false;
    json_object *intent=training_lineage_event(db,p,process,intent_sequence,&cache);
    json_object *observation=get(intent,"observation"),*inputs=get(observation,"inputs");
    const size_t count=json_object_is_type(inputs,json_type_array)?json_object_array_length(inputs):0;
    bool valid=intent && !strcmp(str(intent,"event"),"training_intent") &&
        !strcmp(str(observation,"effect_protocol"),HH_TRAINING_EFFECT) &&
        json_object_get_int64(get(intent,"model_step"))==step-1 &&
        !strcmp(str(observation,"examples_sha256"),str(claim,"examples_sha256")) &&
        count>0 && count<=64;
    int64_t seen[64];
    for(size_t i=0;valid && i<count;i++) {
        json_object *input=json_object_array_get_idx(inputs,i);
        const int64_t proposal=json_object_get_int64(get(input,"proposal_sequence"));
        const int64_t result=json_object_get_int64(get(input,"result_sequence"));
        const char *strategy=str(input,"strategy_id"),*hint=str(input,"hint_attempt_id");
        const bool identified=lineage_positive(input,"proposal_sequence") && lineage_positive(input,"result_sequence") &&
            proposal<result && result<intent_sequence && hex(strategy,64) && (!*hint || uuid(hint)) &&
            lineage_positive(input,"observed_targets");
        for(size_t j=0;j<i;j++) if(seen[j]==proposal) valid=false;
        seen[i]=proposal;
        if(!valid || !identified) {valid=false;break;}
        json_object *receipt=training_lineage_event(db,p,process,result,&cache);
        json_object *admission=get(get(receipt,"observation"),"learning_admission");
        valid=receipt && !strcmp(str(receipt,"event"),"development_consumed") &&
            !strcmp(str(receipt,"strategy_id"),strategy) &&
            same_process_lineage_id(str(receipt,"proposal_id"),process,proposal,true) &&
            !strcmp(str(admission,"temporal_role"),"development") &&
            !strcmp(str(admission,"model"),"admitted_masked") &&
            json_object_get_int64(get(admission,"effective_model_targets"))==json_object_get_int64(get(input,"observed_targets"));
        if(valid && *hint) {
            valid=apply(statement(db,"INSERT INTO evidence.lineage_training_exposures "
                "SELECT scope,target,generation,id,?,?,? FROM evidence.study_attempts "
                "WHERE id=? AND scope=? AND target=? AND generation=?",
                "sslssis",str(row,"event_id"),str(receipt,"event_id"),json_object_get_int64(get(input,"observed_targets")),
                hint,p->scope,p->index,p->generation)) && sqlite3_changes(db)==1;
        }
        json_object_put(receipt);
    }
    json_object_put(intent);
    json_object_put(cache.packet);
    return valid;
}

static int archive_training(sqlite3 *db,const HhPeer *p,json_object *row,json_object *image)
{
    json_object *claim=get(row,"observation");
    const char *model=str(claim,"model_identity"),*before=str(claim,"before_state_sha256"),
        *after=str(claim,"state_sha256"),*event=str(row,"event_id");
    const int64_t step=json_object_get_int64(get(row,"model_step"));
    const int64_t bytes=json_object_get_int64(get(claim,"state_bytes"));
    const char *encoded=json_object_get_string(image);
    const int encoded_bytes=json_object_get_string_len(image);
    if(!hh_lstm_worker((unsigned)p->index) || !hex(model,64) || !hex(before,64) || !hex(after,64) ||
       !lineage_positive(row,"model_step") || !lineage_positive(claim,"state_bytes") ||
       strcmp(str(row,"evaluation_context_id"),p->context) ||
       bytes>HH_TRAINING_IMAGE_MAX || !json_object_is_type(image,json_type_string) ||
       encoded_bytes!=4*((bytes+2)/3) || strspn(encoded,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=")!=(size_t)encoded_bytes)
        return 422;
    unsigned char *decoded=malloc((size_t)encoded_bytes/4*3);
    if(!decoded) return 503;
    int count=EVP_DecodeBlock(decoded,(const unsigned char *)encoded,encoded_bytes);
    if(count>=0 && encoded[encoded_bytes-1]=='=') count--;
    if(count>=0 && encoded[encoded_bytes-2]=='=') count--;
    char actual[65];
    bool valid=count==bytes && mgen_context_key((const char *)decoded,(size_t)bytes,actual) && !strcmp(actual,after);
    free(decoded);
    if(!valid || !valid_training_inputs(db,p,row,step)) return 422;
    sqlite3_stmt *prior=statement(db,"SELECT step,digest,model,binary,context FROM evidence.lineage_training "
        "WHERE scope=? AND target=? AND generation=?","sis",p->scope,p->index,p->generation);
    int rc=prior?sqlite3_step(prior):SQLITE_ERROR;
    bool sequential=(rc==SQLITE_DONE && step==1) || (rc==SQLITE_ROW && sqlite3_column_int64(prior,0)==step-1 &&
        !strcmp((const char *)sqlite3_column_text(prior,1),before) && !strcmp((const char *)sqlite3_column_text(prior,2),model) &&
        !strcmp((const char *)sqlite3_column_text(prior,3),p->binary) && !strcmp((const char *)sqlite3_column_text(prior,4),p->context));
    sqlite3_finalize(prior);
    if(rc!=SQLITE_DONE && rc!=SQLITE_ROW) return 503;
    if(!sequential) return 409;
    return apply(statement(db,"INSERT INTO evidence.lineage_training VALUES(?,?,?,?,?,?,?,?,?,?) "
        "ON CONFLICT(scope,target,generation) DO UPDATE SET step=excluded.step,digest=excluded.digest,image=excluded.image,event_id=excluded.event_id",
        "sisssslsss",p->scope,p->index,p->generation,p->context,model,p->binary,step,after,encoded,event))?204:503;
}

json_object *hh_archive_lineage_state(sqlite3 *db,const HhPeer *p)
{
    if(!db || !strcmp(p->cohort,p->context)) return NULL;
    const int64_t cursor=amount(statement(db,"SELECT COALESCE((SELECT end FROM evidence.local_operations "
        "WHERE scope=? AND target=? AND generation=? ORDER BY start DESC LIMIT 1),0)","sis",p->scope,p->index,p->generation));
    if(cursor<0) return NULL;
    json_object *result=json_object_new_object();
    if(!result) return NULL;
    json_object_object_add(result,"schema",json_object_new_string(HH_LINEAGE_STATE));
    json_object_object_add(result,"cursor",json_object_new_int64(cursor));
    sqlite3_stmt *q=statement(db,"SELECT model,binary,step,digest,image,event_id FROM evidence.lineage_training "
        "WHERE scope=? AND target=? AND generation=? AND context=?","siss",p->scope,p->index,p->generation,p->context);
    const int rc=q?sqlite3_step(q):SQLITE_ERROR;
    if(rc==SQLITE_ROW) {
        const char *const fields[]={"model_identity","binary","step","state_sha256","image","event_id"};
        json_object *model=json_object_new_object();
        if(!model) {sqlite3_finalize(q);json_object_put(result);return NULL;}
        for(unsigned i=0;i<sizeof(fields)/sizeof(*fields);i++)
            json_object_object_add(model,fields[i],i==2?json_object_new_int64(sqlite3_column_int64(q,(int)i)):
                json_object_new_string((const char *)sqlite3_column_text(q,(int)i)));
        json_object_object_add(result,"training",model);
    }
    sqlite3_finalize(q);
    if(rc!=SQLITE_DONE && rc!=SQLITE_ROW) {json_object_put(result);return NULL;}
    return result;
}

int hh_archive_local_operations(sqlite3 *db,const HhPeer *p,json_object *packet)
{
    bool live=!strcmp(p->cohort,p->context);
    bool full=!live && !strcmp(str(packet,"schema"),HH_LINEAGE_PROTOCOL);
    if((!full && strcmp(str(packet,"schema"),live?"hh-development-operations/1":"hh-local-operations/1")) ||
       strcmp(str(packet,"run"),p->generation) || strcmp(str(packet,"cohort"),p->cohort) ||
       !keys(packet,full?" schema cohort run start end rows training_image ":" schema cohort run start end rows ") || !positive_integer(get(packet,"start")) ||
       !lineage_positive(packet,"end") || json_object_get_uint64(get(packet,"start"))>INT64_MAX) return 422;
    if(full && (!hex(p->binary,64) || !uuid(p->inbox) || !uuid(p->generation) || p->index<0 || p->index>=HH_WORKERS)) return 422;
    int64_t first=json_object_get_int64(get(packet,"start")),end=json_object_get_int64(get(packet,"end"));
    json_object *rows=get(packet,"rows");
    if(end<=first || !json_object_is_type(rows,json_type_array) || !json_object_array_length(rows) ||
       json_object_array_length(rows)>(live?HH_LIVE_DEVELOPMENT_ROWS:256)) return 422;
    if(live && end-first!=(int64_t)json_object_array_length(rows)) return 422;
    json_object *image=get(packet,"training_image"),*effect=NULL;
    char wire_digest[65];
    if(full) for(size_t i=0;i<json_object_array_length(rows);i++) {
        json_object *row=json_object_array_get_idx(rows,i);
        if(training_row(row)) {
            if(effect) return 422;
            effect=row;
        }
    }
    if(!!effect!=!!image) return 422;
    if(image) {
        const char *raw=json_object_to_json_string_ext(packet,JSON_C_TO_STRING_PLAIN);
        if(!raw || !mgen_context_key(raw,strlen(raw),wire_digest)) return 503;
        json_object_get(image);
        json_object_object_del(packet,"training_image");
    }
    const char *body=json_object_to_json_string_ext(packet,JSON_C_TO_STRING_PLAIN);
    int64_t received=time(NULL);
    char digest[65];
    if(!body || received<0 || ((live || full) && !mgen_context_key(body,strlen(body),digest)) ||
       sqlite3_exec(db,"BEGIN IMMEDIATE",NULL,NULL,NULL)!=SQLITE_OK) {json_object_put(image);return 503;}
    if(live) {
        int retry=live_development_retry(db,p,first,end,digest,body);
        if(retry) {
            sqlite3_exec(db,"ROLLBACK",NULL,NULL,NULL);
            return retry;
        }
        if(!live_development_room(db,received)) {
            sqlite3_exec(db,"ROLLBACK",NULL,NULL,NULL);
            return 503;
        }
    }
    int status=204;
    sqlite3_stmt *development_insert=NULL,*lineage_insert=NULL;
    if(!apply(statement(db,"INSERT OR IGNORE INTO evidence.local_operations VALUES(?,?,?,?,?,?,?)","sisllsl",p->scope,p->index,p->generation,first,end,body,received))) status=503;
    bool inserted=status==204 && sqlite3_changes(db)!=0;
    if(status==204 && !inserted) {
        int same=scalar(statement(db,"SELECT count(*) FROM evidence.local_operations WHERE scope=? AND target=? AND generation=? AND start=? AND body=?",
                                  "sisls",p->scope,p->index,p->generation,first,body));
        status=same==1?204:same<0?503:full?409:422;
        if(status==204 && image) {
            same=scalar(statement(db,"SELECT count(*) FROM evidence.lineage_batch_wire WHERE "
                "scope=? AND target=? AND generation=? AND start=? AND digest=?","sisls",p->scope,p->index,p->generation,first,wire_digest));
            status=same==1?204:same<0?503:409;
        }
    } else if (inserted && !live) {
        const int64_t frontier=amount(statement(db,"SELECT coalesce((SELECT end FROM evidence.lineage_batches "
            "WHERE scope=? AND target=? AND generation=? ORDER BY start DESC LIMIT 1),0)","sis",p->scope,p->index,p->generation));
        if(frontier<0) status=503;
        else if(frontier && (!full || frontier!=first)) status=409;
        else if(full) {
            int64_t overlap=frontier?frontier:amount(statement(db,"SELECT coalesce((SELECT end FROM evidence.local_operations "
                "WHERE scope=? AND target=? AND generation=? AND start<>? ORDER BY start DESC LIMIT 1),0)",
                "sisl",p->scope,p->index,p->generation,first));
            if(overlap<0) status=503;
            else if(overlap>first) status=409;
            else if(!apply(statement(db,"INSERT INTO evidence.lineage_batches VALUES(?,?,?,?,?,?,?,?)",
                "sisllsss",p->scope,p->index,p->generation,first,end,digest,p->inbox,p->binary)) ||
                sqlite3_prepare_v2(db,"INSERT OR IGNORE INTO evidence.lineage_event_index VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                    -1,&lineage_insert,NULL)!=SQLITE_OK) status=503;
        }
    }
    for(size_t i=0;inserted && status==204 && i<json_object_array_length(rows);i++) {
        json_object *row=json_object_array_get_idx(rows,i);
        const char *event=str(row,"event"),*native=str(row,"strategy_id"),*a=str(row,"parent_id"),*b=str(row,"donor_id");
        if(full) {
            status=archive_lineage_row(lineage_insert,p,row,i?json_object_array_get_idx(rows,i-1):NULL,first,(int)i);
            if(status!=204) break;
        }
        if(!strcmp(event,"lstm_telemetry")) {
            if(!valid_lstm_telemetry(p,row,full)) status=422;
            continue;
        }
        const bool link=!strcmp(event,"proposed") || !strcmp(event,"pending_observed");
        if(full && strcmp(event,"development_outcome") && strcmp(event,"hh_development")
           && (!link || (!hex(a,64) && !hex(b,64)))) continue;
        const char *fields=live?" event event_id strategy_id observation ":
            " event event_id strategy_id operator parent_id donor_id hint_attempt margin_cents eligible descriptor observation ";
        if(!hex(native,64) || (!full && !keys(row,fields)) || (live && strcmp(event,"development_outcome"))) {status=422;break;}
        if(!strcmp(event,"development_outcome")) {
            if(!development_insert && sqlite3_prepare_v2(db,"INSERT INTO evidence.development_outcomes "
                "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)",-1,&development_insert,NULL)!=SQLITE_OK) {status=503;break;}
            status=archive_development_outcome(development_insert,p,row,first,(int)i);
        } else if(!strcmp(event,"hh_development")) {
            const char *attempt=str(row,"hint_attempt");
            if(!json_object_is_type(get(row,"descriptor"),json_type_object) || !json_object_is_type(get(row,"margin_cents"),json_type_int) ||
               !json_object_is_type(get(row,"eligible"),json_type_boolean) || (*attempt && !uuid(attempt))) {status=422;break;}
            if(*attempt) {
                if(!apply(statement(db,"INSERT OR IGNORE INTO evidence.local_carriers SELECT ?,?,?,?,?,0,1.0 WHERE EXISTS("
                    "SELECT 1 FROM evidence.study_attempts WHERE id=? AND scope=? AND target=? AND generation=?)","sisssssis",
                    p->scope,p->index,p->generation,native,attempt,attempt,p->scope,p->index,p->generation))) status=503;
            } else if(!local_credit(db,p,row,native)) status=503;
        } else if(link) {
            if((*a && !hex(a,64)) || (*b && !hex(b,64))) {status=422;break;}
            double decay=*a && *b && strcmp(a,b)?.25:.5;
            if(!inherit_local(db,p,native,a,decay) || (strcmp(a,b) && !inherit_local(db,p,native,b,decay))) status=503;
        } else status=422;
    }
    sqlite3_finalize(lineage_insert);
    sqlite3_finalize(development_insert);
    if(status==204 && inserted && image) {
        status=archive_training(db,p,effect,image);
        if(status==204 && !apply(statement(db,"INSERT INTO evidence.lineage_batch_wire VALUES(?,?,?,?,?)","sisls",
            p->scope,p->index,p->generation,first,wire_digest))) status=503;
    }
    json_object_put(image);
    if(status==204 && live && inserted && !apply(statement(db,"INSERT INTO evidence.live_development_batches VALUES(?,?,?,?,?)",
        "sisll",p->scope,p->index,p->generation,first,received+HH_LIVE_DEVELOPMENT_TTL))) status=503;
    if(status==204 && live && inserted && !apply(statement(db,live_development_receipt_sql,
        "sislls",p->scope,p->index,p->generation,first,end,digest))) status=503;
    if(status==204 && sqlite3_exec(db,"COMMIT",NULL,NULL,NULL)==SQLITE_OK) return 204;
    sqlite3_exec(db,"ROLLBACK",NULL,NULL,NULL);return status==204?503:status;
}
int hh_archive_opportunities(sqlite3 *db,const HhPeer *p,json_object *packet)
{
    json_object *rows=get(packet,"rows");
    const char *epoch=str(packet,"epoch");
    if(!strcmp(p->cohort,p->context) || strcmp(str(packet,"cohort"),p->cohort) ||
       strcmp(str(packet,"run"),p->generation) || strcmp(str(packet,"schema"),"hh-opportunities/1") ||
       !keys(packet," schema cohort epoch run first rows ") || !uuid(epoch) ||
       !positive_integer(get(packet,"first")) || !json_object_is_type(rows,json_type_array)) return 422;
    int64_t first=json_object_get_int64(get(packet,"first"));
    size_t count=json_object_array_length(rows);
    if(first<1 || !count || count>128 || first>INT64_MAX-(int64_t)count) return 422;
    const char *const reasons[]={"scheduled","ready","pending","offline","capacity","lease_requested","no_compatible_donor","no_slot","idle_probe","retry","cooldown"};
    const char *const offers[]={"input_offer_available","input_offer_removed","input_ack_confirmed","input_ack_retry","input_ack_refused"};
    const char *const identifiers[]={"input_connected","input_disconnected","input_claimed","input_released",
        "input_lease_confirmed","input_lease_retry","input_lease_refused","input_result_confirmed","input_result_retry","input_result_refused"};
    for(size_t i=0;i<count;i++) {
        json_object *row=json_object_array_get_idx(rows,i);
        if(!json_object_is_type(row,json_type_array)) return 422;
        size_t width=json_object_array_length(row);
        if(width!=4 && width!=5) return 422;
        json_object *stamp=json_object_array_get_idx(row,0),*reason=json_object_array_get_idx(row,1),
                    *n=json_object_array_get_idx(row,2),*ref=json_object_array_get_idx(row,3),*detail=json_object_array_get_idx(row,4);
        if(!positive_integer(stamp) || !json_object_is_type(reason,json_type_string) ||
           !positive_integer(n) || json_object_get_int64(n)<1 ||
           (ref && (!json_object_is_type(ref,json_type_string) || (!uuid(json_object_get_string(ref)) && !hex(json_object_get_string(ref),64))))) return 422;
        if(width==5 && !json_object_is_type(detail,json_type_string)) return 422;
        const char *name=json_object_get_string(reason),*id=ref?json_object_get_string(ref):"",
                   *binding=detail?json_object_get_string(detail):"";
        if(known(name,reasons,sizeof reasons/sizeof *reasons)>=0) {
            if(width==5 && (strcmp(name,"lease_requested") || json_object_get_int64(n)!=1 || !hex(id,64) || !uuid(binding))) return 422;
        } else {
            if(json_object_get_int64(n)!=1) return 422;
            if(!strcmp(name,"input_begin")) {
                if(width!=5 || strcmp(id,epoch) || !hex(binding,16)) return 422;
            } else if(!strcmp(name,"input_draw")) {
                if(width!=5 || ref || !hex(binding,16)) return 422;
            } else if(!strcmp(name,"input_outcome") || !strcmp(name,"input_recovered")) {
                if(width!=5 || !uuid(id) || !hex(binding,64)) return 422;
            } else if(known(name,offers,sizeof offers/sizeof *offers)>=0) {
                if(width!=4 || !hex(id,64)) return 422;
            } else if(known(name,identifiers,sizeof identifiers/sizeof *identifiers)>=0) {
                if(width!=4 || !uuid(id)) return 422;
            } else return 422;
        }
    }
    const char *body=json_object_to_json_string_ext(packet,JSON_C_TO_STRING_PLAIN);
    if(!apply(statement(db,"INSERT OR IGNORE INTO evidence.opportunities SELECT ?,?,?,?,?,?,?,? WHERE NOT EXISTS ("
        "SELECT 1 FROM evidence.opportunities WHERE cohort=? AND target=? AND generation=? AND epoch=? "
        "AND first<? AND first+rows_count>?)","sissllslsissll",
        p->cohort,p->index,p->generation,epoch,first,(int64_t)count,body,(int64_t)time(NULL),
        p->cohort,p->index,p->generation,epoch,first+(int64_t)count,first))) return 503;
    if(sqlite3_changes(db)) return 204;
    int same=scalar(statement(db,"SELECT count(*) FROM evidence.opportunities WHERE cohort=? AND target=? AND generation=? AND epoch=? AND first=? AND body=?",
        "sissls",p->cohort,p->index,p->generation,epoch,first,body));
    return same==1?204:same==0?422:503;
}
void hh_archive_prune(sqlite3 *db)
{
    int64_t now=time(NULL);
    apply(statement(db,"UPDATE attempts SET finished=expires,outcome='expired',eligible=0,elapsed_cost_ns=0 WHERE finished IS NULL AND expires<=?","l",now));
    apply(statement(db,"DELETE FROM attempts WHERE finished IS NOT NULL AND finished<?","l",now-30*86400));
    apply(statement(db,"DELETE FROM withdrawn WHERE expires<?","l",now));
    apply(statement(db,"DELETE FROM late_children WHERE expires<?","l",now));
    apply(statement(db,"DELETE FROM compact_receipts WHERE expires<?","l",now));
    apply(statement(db,"DELETE FROM components WHERE created<?","l",now-HH_OFFER_TTL));
    apply(statement(db,"DELETE FROM ancestry WHERE at<?","l",now-30*86400));
    apply(statement(db,"DELETE FROM evidence.retained_attempts WHERE id IN(SELECT a.id FROM evidence.retained_attempts a "
        "WHERE a.finished<? AND NOT EXISTS(SELECT 1 FROM evidence.study_scopes s WHERE s.scope=a.scope) "
        "ORDER BY a.finished LIMIT 2048)","l",now-30*86400));
    retire_batch(db,now,false);
    writer_room(db);
}
json_object *hh_archive_feedback(sqlite3 *db,const HhPeer *p,int64_t since,bool receiving)
{
    const char *columns="SELECT f.revision,f.family,f.target,f.mode,f.samples,f.eligible,f.elapsed,coalesce(nullif(f.latest,''),a.body),f.state,f.attempt_id,f.offer_id,f.source,"
        "f.n_gain,f.gain,f.gain2,m.samples,m.eligible,m.elapsed,f.generation FROM source_feedback f LEFT JOIN measured_feedback m "
        "USING(scope,source,generation,family,target,mode) LEFT JOIN attempts a ON a.id=f.attempt_id ";
    char sql[600];
    snprintf(sql,sizeof sql,"%s%s ORDER BY f.revision LIMIT 1",columns,receiving ? "WHERE f.scope=? AND f.target=? AND f.revision>?" :
             "WHERE f.scope=? AND f.source=? AND f.generation=? AND f.revision>?");
    sqlite3_stmt *q=receiving?statement(db,sql,"sil",p->scope,p->index,since):statement(db,sql,"sisl",p->scope,p->index,p->generation,since);
    json_object *row=NULL;
    if(q && sqlite3_step(q)==SQLITE_ROW) {
        row=json_object_new_object();
        if(row) {
            json_object_object_add(row,"scope",json_object_new_string(p->scope));
            json_object_object_add(row,"revision",json_object_new_int64(sqlite3_column_int64(q,0)));
            json_object_object_add(row,"family",json_object_new_string((const char *)sqlite3_column_text(q,1)));
            json_object_object_add(row,"target",json_object_new_string(hh_worker_name((unsigned)sqlite3_column_int(q,2))));
            json_object_object_add(row,"mode",json_object_new_string((const char *)sqlite3_column_text(q,3)));
            json_object_object_add(row,"samples",json_object_new_int64(sqlite3_column_int64(q,4)));
            json_object_object_add(row,"eligible",json_object_new_int64(sqlite3_column_int64(q,5)));
            json_object_object_add(row,"elapsed_cost_ns",json_object_new_int64(sqlite3_column_int64(q,6)));
            json_object_object_add(row,"source",json_object_new_string(hh_worker_name((unsigned)sqlite3_column_int(q,11))));
            json_object_object_add(row,"n_gain",json_object_new_int64(sqlite3_column_int64(q,12)));
            json_object_object_add(row,"gain",json_object_new_double(sqlite3_column_double(q,13)));
            json_object_object_add(row,"gain2",json_object_new_double(sqlite3_column_double(q,14)));
            json_object_object_add(row,"measured_samples",json_object_new_int64(sqlite3_column_int64(q,15)));
            json_object_object_add(row,"measured_eligible",json_object_new_int64(sqlite3_column_int64(q,16)));
            json_object_object_add(row,"measured_elapsed_ns",json_object_new_int64(sqlite3_column_int64(q,17)));
            sqlite3_stmt *cost=statement(db,"SELECT w.samples,w.relay_cpu_sec,w.scoring_cpu_sec,w.control_cpu_sec,w.training_wall_sec,"
                "w.relay_samples,w.scoring_samples,w.control_samples,w.training_samples,r.samples,r.charged_seconds FROM selector_work_feedback w "
                "LEFT JOIN selector_resource_feedback r USING(scope,source,generation,family,target,mode) "
                "WHERE w.scope=? AND w.source=? AND w.generation=? AND w.family=? AND w.target=? AND w.mode=?",
                "sissis",p->scope,sqlite3_column_int(q,11),(const char *)sqlite3_column_text(q,18),(const char *)sqlite3_column_text(q,1),
                sqlite3_column_int(q,2),(const char *)sqlite3_column_text(q,3));
            if(cost && sqlite3_step(cost)==SQLITE_ROW) {
                const char *const phases[]={"relay_cpu","scoring_cpu","control_cpu","training_wall"};
                json_object *work=json_object_new_object();
                if(work) {
                    json_object_object_add(work,"samples",json_object_new_int64(sqlite3_column_int64(cost,0)));
                    for(unsigned i=0;i<sizeof phases/sizeof *phases;i++) {
                        json_object *phase=json_object_new_object();
                        if(!phase) continue;
                        int64_t samples=sqlite3_column_int64(cost,5+(int)i);
                        json_object_object_add(phase,"samples",json_object_new_int64(samples));
                        json_object_object_add(phase,"seconds",samples?json_object_new_double(sqlite3_column_double(cost,1+(int)i)):NULL);
                        json_object_object_add(work,phases[i],phase);
                    }
                    if(sqlite3_column_type(cost,9)!=SQLITE_NULL) {
                        json_object *resource=json_object_new_object();
                        if(resource) {
                            const int64_t samples=sqlite3_column_int64(cost,9);
                            json_object_object_add(resource,"samples",json_object_new_int64(samples));
                            json_object_object_add(resource,"seconds",samples?json_object_new_double(sqlite3_column_double(cost,10)):NULL);
                            json_object_object_add(work,"resource_accounting",resource);
                        }
                    }
                    json_object_object_add(row,"measured_team_work",work);
                }
            }
            sqlite3_finalize(cost);
            sqlite3_stmt *delayed=statement(db,"SELECT weight,gain FROM ancestral_gain WHERE scope=? AND source=? AND generation=? AND family=? AND target=? AND mode=?",
                "sissis",p->scope,sqlite3_column_int(q,11),(const char *)sqlite3_column_text(q,18),(const char *)sqlite3_column_text(q,1),
                sqlite3_column_int(q,2),(const char *)sqlite3_column_text(q,3));
            if(delayed && sqlite3_step(delayed)==SQLITE_ROW) {
                json_object_object_add(row,"ancestral_weight",json_object_new_double(sqlite3_column_double(delayed,0)));
                json_object_object_add(row,"ancestral_gain",json_object_new_double(sqlite3_column_double(delayed,1)));
            }
            sqlite3_finalize(delayed);
            const char *text=receiving?NULL:(const char *)sqlite3_column_text(q,7);
            if(text && *text) json_object_object_add(row,"latest",parse_offer(text));
            json_object_object_add(row,"outcome",json_object_new_string((const char *)sqlite3_column_text(q,8)));
            json_object_object_add(row,"attempt_id",json_object_new_string((const char *)sqlite3_column_text(q,9)));
            json_object_object_add(row,"offer_id",json_object_new_string((const char *)sqlite3_column_text(q,10)));
        }
    }
    sqlite3_finalize(q);
    return row;
}
json_object *hh_archive_traffic(sqlite3 *db,const HhPeer peers[HH_WORKERS])
{
    json_object *arr=json_object_new_array();
    if(!arr) return NULL;
    for(int src=0;src<HH_WORKERS;src++) {
        const HhPeer *donor=&peers[src];
        if(!*donor->generation) continue;
        int64_t offered=amount(statement(db,"SELECT coalesce(sum(n),0) FROM transport_counts WHERE scope=? AND source=? AND target=-1 AND generation=?","sis",donor->scope,src,donor->generation));
        if(offered<0) {json_object_put(arr);return NULL;}
        for(int target=0;target<HH_WORKERS;target++) {
            const HhPeer *recipient=&peers[target];
            if(src==target || strcmp(donor->scope,recipient->scope)) continue;
            int64_t received=amount(statement(db,"SELECT coalesce(sum(n),0) FROM transport_counts WHERE scope=? AND source=? AND target=? AND generation=?",
                "siis",donor->scope,src,target,recipient->generation));
            if(received<0) {json_object_put(arr);return NULL;}
            json_object *row=json_object_new_object();
            json_object_object_add(row,"source",json_object_new_string(hh_worker_name((unsigned)src)));
            json_object_object_add(row,"target",json_object_new_string(hh_worker_name((unsigned)target)));
            json_object_object_add(row,"offered",json_object_new_int64(offered));
            json_object_object_add(row,"received",json_object_new_int64(received));
            json_object_array_add(arr,row);
        }
    }
    return arr;
}
json_object *hh_archive_edges(sqlite3 *db,const HhPeer peers[HH_WORKERS])
{
    static const char *const fields[]={"attempted","evaluated","cached","eligible","retained","trained","duplicate","incompatible","unfinished",
        "elapsed_cost_ns","fidelity_matched","fidelity_diverged","fidelity_uncomparable","unknown","no_budget","no_variation","expired","abandoned"};
    enum { MEASURES=sizeof fields/sizeof *fields };
    json_object *arr=json_object_new_array();
    if(!arr) return NULL;
    for(int t=0;t<HH_WORKERS;t++) {
        const HhPeer *p=&peers[t];
        if(!*p->generation) continue;
        int64_t totals[HH_WORKERS][4][MEASURES]={0},lease_start[HH_WORKERS][4]={0};
        sqlite3_stmt *lease=statement(db,"SELECT source,mode,min(reserved) FROM attempts WHERE scope=? AND target=? AND generation=? "
            "AND finished IS NULL AND expires>? GROUP BY source,mode","sisl",p->scope,t,p->generation,(int64_t)time(NULL));
        if(!lease) {json_object_put(arr);return NULL;}
        int lease_rc;
        while((lease_rc=sqlite3_step(lease))==SQLITE_ROW) {
            int src=sqlite3_column_int(lease,0),mode=known((const char *)sqlite3_column_text(lease,1),modes,4);
            if(src>=0 && src<HH_WORKERS && mode>=0) lease_start[src][mode]=sqlite3_column_int64(lease,2);
        }
        sqlite3_finalize(lease);
        if(lease_rc!=SQLITE_DONE) {json_object_put(arr);return NULL;}
        {
            sqlite3_stmt *q=statement(db,"SELECT source,mode,outcome,eligible,fidelity,n,elapsed FROM outcome_counts "
                "WHERE scope=? AND target=? AND generation=?","sis",p->scope,t,p->generation);
            if(!q) {json_object_put(arr);return NULL;}
            int rc;
            while((rc=sqlite3_step(q))==SQLITE_ROW) {
                int src=sqlite3_column_int(q,0),m=known((const char *)sqlite3_column_text(q,1),modes,4);
                if(src<0 || src>=HH_WORKERS || m<0) continue;
                int64_t *sum=totals[src][m],n=sqlite3_column_int64(q,5);
                const char *outcome=(const char *)sqlite3_column_text(q,2),*f=(const char *)sqlite3_column_text(q,4);
                bool retained=!strcmp(outcome,"retained"),trained=!strcmp(outcome,"trained");
                sum[0]+=n;
                if(m!=3 && (trained || retained || !strcmp(outcome,"evaluated"))) sum[1]+=n;
                if(!strcmp(outcome,"cached") || (m==3 && (trained || retained))) sum[2]+=n;
                if(sqlite3_column_int(q,3)) sum[3]+=n;
                if(retained) sum[4]+=n;
                if(trained) sum[5]+=n;
                if(!strcmp(outcome,"duplicate")) sum[6]+=n;
                if(!strcmp(outcome,"incompatible")) sum[7]+=n;
                if(!strcmp(outcome,"unfinished")) sum[8]+=n;
                sum[9]+=sqlite3_column_int64(q,6);
                if(!strcmp(f,"matched")) sum[10]+=n;
                if(!strcmp(f,"diverged")) sum[11]+=n;
                if(!strcmp(f,"uncomparable")) sum[12]+=n;
                if(!strcmp(outcome,"unknown")) sum[13]+=n;
                if(!strcmp(outcome,"no_budget")) sum[14]+=n;
                if(!strcmp(outcome,"no_variation")) sum[15]+=n;
                if(!strcmp(outcome,"expired")) sum[16]+=n;
                if(!strcmp(outcome,"abandoned")) sum[17]+=n;
            }
            sqlite3_finalize(q);
            if(rc!=SQLITE_DONE) {json_object_put(arr);return NULL;}
        }
        for(int src=0;src<HH_WORKERS;src++) {
            if(src==t || strcmp(p->scope,peers[src].scope)) continue;
            for(int m=0;m<4;m++) {
                if(strcmp(p->mode,"all") && strcmp(p->mode,"placebo") && strcmp(p->mode,modes[m])) continue;
                json_object *row=json_object_new_object();
                if(!row) {json_object_put(arr);return NULL;}
                json_object_object_add(row,"source",json_object_new_string(hh_worker_name((unsigned)src)));json_object_object_add(row,"target",json_object_new_string(hh_worker_name((unsigned)t)));
                json_object_object_add(row,"mode",json_object_new_string(modes[m]));
                if(lease_start[src][m]) json_object_object_add(row,"oldest_lease_seconds",json_object_new_int64(time(NULL)-lease_start[src][m]));
                for(size_t j=0;j<MEASURES;j++) json_object_object_add(row,fields[j],json_object_new_int64(totals[src][m][j]));
                json_object_array_add(arr,row);
            }
        }
    }
    return arr;
}
