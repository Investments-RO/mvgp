#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "mgen-final-client.h"
#include "mgen-hints.h"
#include "mgen-hints-catalog.h"
#include "mgen-rule-counters.h"

#include <stdlib.h>
#include <time.h>

bool gp_prepare_final(const GpContract *contract, const GpGenome *genome, GpFinalPlan *plan)
{
    unsigned int complexity;
    *plan = (GpFinalPlan){0};
    if(genome->stop_multiple && !gp_risk_allowed(contract->risk_domain,genome->risk_bp)) return false;
    if(!gp_export_plan(genome, &plan->bytes, &plan->size, &complexity)) return false;
    plan->risk = gp_strategy_risk(contract, genome);
    return true;
}

bool gp_validate_final(const GpContract *contract, const GpGenome *genome, MgenFinalVerdict *verdict)
{
    GpFinalPlan plan;
    *verdict = (MgenFinalVerdict){ .gate = GP_GATE_ERROR };
    if(!gp_prepare_final(contract, genome, &plan)) return false;
    json_object *source = gp_descriptor(genome);
    bool received = mgen_final_validate(contract, plan.bytes, plan.size, &plan.risk, source, verdict, &gp_stopping);
    json_object_put(source);
    free(plan.bytes);
    return received;
}

void gp_attach_archive_strategy(json_object *report, const GpGenome *genome, const char *generation)
{
    json_object_object_add(report, "generation", json_object_new_string(generation));
    json_object_object_add(json_object_object_get(report, "provenance"), "grammar", json_object_new_string("mgen2/1"));
    json_object_object_add(report, "strategy", gp_descriptor(genome));
}
bool gp_hint_key(const GpContract *contract, const GpGenome *genome, char digest[65])
{
    GpFinalPlan plan;
    if(!gp_prepare_final(contract, genome, &plan)) return false;
    const bool ok = mgen_final_key(plan.bytes, plan.size, &plan.risk, digest);
    free(plan.bytes);
    return ok;
}


unsigned gp_hint_capabilities(const json_object *offer)
{
    const json_object *desc=json_object_object_get(offer,"strategy");
    GpGenome parsed;
    unsigned supported=HH_EXACT;
    if(gp_hint_descriptor(&parsed,desc)) supported|=HH_VARIATION|HH_REUSE;
    const char *role=json_object_get_string(json_object_object_get(offer,"component_role"));
    if(role && strchr(role,':')) {
        if(hh_typed_subtree(offer,role) && gp_hint_subtree_supported(hh_subtree(offer,role)))
            supported|=HH_COMPONENT|(!strncmp(role,"entry:",6)?HH_ENTRY_PART:HH_EXIT_PART);
        return supported;
    }
    GpGenome probe={0};
    probe.entry.kind=UINT8_MAX;probe.exit.kind=UINT8_MAX;
    if((!role || !strcmp(role,"entry")) && gp_hint_component(&probe,desc,true)) supported|=HH_COMPONENT|HH_ENTRY_PART;
    if((!role || !strcmp(role,"exit")) && gp_hint_component(&probe,desc,false)) supported|=HH_COMPONENT|HH_EXIT_PART;
    return supported;
}
const char *gp_hint_construct(const GpContract *contract, const json_object *offer, const char *mode,
                              GpGenome *genome, GpRandom *random, char digest[65])
{
    json_object *desc=json_object_object_get(offer,"strategy");
    const char *donor_id=json_object_get_string(json_object_object_get(offer,"strategy_id"));
    if(!donor_id || !desc) return "incompatible";
    if(!strcmp(mode,"component")) {
        const char *delivery=json_object_get_string(json_object_object_get(offer,"delivery_class"));
        const char *part=json_object_get_string(json_object_object_get(offer,"component_role"));
        if(part && strchr(part,':')) {
            json_object *host=gp_descriptor(genome),*child=hh_graft_subtree(offer,host);
            bool entry=!strncmp(part,"entry:",6);
            bool compiled=child && gp_hint_component(genome,child,entry);
            json_object_put(child);json_object_put(host);
            if(!compiled) return "incompatible_subtree";
        } else
        if(json_object_object_get(offer,"component_role") || (delivery && !strcmp(delivery,"component"))) {
            const char *role=json_object_get_string(json_object_object_get(offer,"component_role"));
            if(!role || (strcmp(role,"entry") && strcmp(role,"exit")) ||
               !gp_hint_component(genome,desc,!strcmp(role,"entry"))) return "incompatible";
        } else {
            const bool entry=gp_pick(random,2)==0;
            if(!gp_hint_component(genome,desc,entry) && !gp_hint_component(genome,desc,!entry)) return "incompatible";
        }
    } else {
        if(!gp_hint_descriptor(genome,desc) || !gp_hint_key(contract,genome,digest) || strcmp(donor_id,digest)) {
            digest[0]=0;
            return "incompatible";
        }
        if(!strcmp(mode,"exact") || !strcmp(mode,"reuse")) return NULL;
        if(strcmp(mode,"variation")) return "incompatible";
        enum HhRepair axis=hh_repair(offer);
        if(axis==HH_REPAIR_COST || axis==HH_REPAIR_STABILITY) {
            GpRule *rule=axis==HH_REPAIR_COST ? &genome->exit : &genome->entry;
            GpRule variant=*rule;
            gp_mutate_signal(&variant,axis==HH_REPAIR_STABILITY,random);
            if(variant.kind==rule->kind && variant.first>rule->first) *rule=variant;
        } else if(axis==HH_REPAIR_ACTIVITY) gp_mutate_signal(&genome->entry,true,random);
        else if(axis==HH_REPAIR_PROFIT) gp_mutate_signal(&genome->exit,false,random);
        else if(axis==HH_REPAIR_RISK && genome->stop_multiple && genome->risk_bp>contract->risk_domain.min_bp)
            genome->risk_bp-=1u+gp_pick(random,genome->risk_bp-contract->risk_domain.min_bp);
        else if(axis==HH_REPAIR_RISK) gp_mutate_signal(&genome->exit,false,random);
        else gp_scaled_neighbor(contract->risk_domain, genome,gp_random(random),0);
    }
    if(!gp_hint_key(contract,genome,digest)) return "incompatible";
    mgen_rule_count_generated(1);
    return !strcmp(donor_id,digest) ? "no_variation" : NULL;
}

static GpHintPoint hint_point(const GpContract *c, const GpHintEvidence *e)
{
    GpHintPoint p={.used=true,.eligible=e->eligible,.mask=e->mask,.margin=INT64_MAX};
    for(int i=0;i<c->historical_count;i++) if(e->mask & (1u<<i)) {
        int64_t target=c->historical_cents[i], margin;
        if(target>=0) {
            if(__builtin_sub_overflow(e->net_cents[i],target,&margin)) margin=INT64_MIN;
            if(margin<p.margin) p.margin=margin;
            p.profit_gap=fmax(p.profit_gap, -(double)margin / fmax(1., (double)target));
        }
        int trades=c->historical_min_trades[i];
        if(trades>0) p.trades_gap=fmax(p.trades_gap,1.-(double)e->trades[i]/trades);
    }
    if(p.margin==INT64_MAX) p.margin=INT64_MIN;
    if((c->drawdown_stages & GP_DD_DEVELOPMENT) && c->risk.max_drawdown_pct>0)
        p.dd_gap=fmax(0., e->drawdown/c->risk.max_drawdown_pct-1.);
    return p;
}

int64_t gp_hint_margin(const GpContract *c, const GpHintEvidence *e)
{
    return hint_point(c,e).margin;
}

bool gp_hint_read_masked(const GpContract *c,const json_object *offer,GpHintEvidence *e)
{
    const char *local=hh_label_profile();
    json_object *observed=json_object_object_get(offer,"development");
    const char *source=json_object_get_string(json_object_object_get(observed,"label_profile"));
    const char *profile=json_object_get_string(json_object_object_get(offer,"reuse_observations"));
    if(!profile || (strcmp(profile,"annual-net-trades:global-dd") && strcmp(profile,"annual-net-trades-dd:global-dd"))) return false;
    json_object *years=json_object_object_get(observed,"years");
    if(!local || !source || strcmp(local,source) || !json_object_get_boolean(json_object_object_get(offer,"reuse_qualified")) ||
       !json_object_is_type(years,json_type_array) || !json_object_array_length(years) || json_object_array_length(years)>(size_t)c->historical_count) return false;
    bool complete=json_object_get_boolean(json_object_object_get(observed,"complete"));
    GpHintEvidence value={.complete=complete,.eligible=complete};
    const char *ledger=json_object_get_string(json_object_object_get(observed,"ledger_sha256"));
    if(ledger && strlen(ledger)==64 && strspn(ledger,"0123456789abcdef")==64) memcpy(value.ledger_sha256,ledger,65);
    value.from=json_object_get_int64(json_object_object_get(observed,"observed_from"));
    value.until=json_object_get_int64(json_object_object_get(observed,"observed_until"));
    json_object *dd=json_object_object_get(observed,"drawdown_pct");
    if(value.from!=(c->from>c->first_bar?c->from:c->first_bar) || value.until<=value.from || value.until>c->holdout ||
       (complete && (value.until!=c->holdout || json_object_array_length(years)!=(size_t)c->historical_count)) ||
       (!json_object_is_type(dd,json_type_int) && !json_object_is_type(dd,json_type_double))) return false;
    value.drawdown=json_object_get_double(dd);
    if(!isfinite(value.drawdown) || value.drawdown<0) return false;
    if((c->drawdown_stages & GP_DD_DEVELOPMENT) && c->risk.max_drawdown_pct > 0 &&
       gp_drawdown_blocks(value.drawdown, c->risk.max_drawdown_pct))
        value.eligible=false;
    for(size_t index=0;index<json_object_array_length(years);index++) {
        json_object *row=json_object_array_get_idx(years,index), *net=json_object_object_get(row,"net_cents");
        int i=0,year=json_object_get_int(json_object_object_get(row,"year"));
        while(i<c->historical_count && c->historical_years[i]!=year) i++;
        time_t end=(time_t)value.until;
        struct tm date;
        if(i==c->historical_count || (value.mask&(1u<<i)) || !gmtime_r(&end,&date) ||
           (!complete && year>=date.tm_year+1900)) return false;
        json_object *trades=json_object_object_get(row,"trades"), *annual_dd=json_object_object_get(row,"drawdown_pct");
        if(json_object_get_int(json_object_object_get(row,"year"))!=c->historical_years[i] ||
           !json_object_is_type(net,json_type_int) || !json_object_is_type(trades,json_type_int) ||
           json_object_get_int64(trades)<0 || json_object_get_uint64(trades)>UINT32_MAX) return false;
        value.mask|=(uint16_t)(1u<<i);
        value.net_cents[i]=json_object_get_int64(net);
        value.trades[i]=(uint32_t)json_object_get_uint64(trades);
        if(annual_dd && !strcmp(profile,"annual-net-trades-dd:global-dd")) {
            if(!json_object_is_type(annual_dd,json_type_int) && !json_object_is_type(annual_dd,json_type_double)) return false;
            value.year_drawdown[i]=json_object_get_double(annual_dd);
            if(!isfinite(value.year_drawdown[i]) || value.year_drawdown[i]<0) return false;
            value.dd_mask|=(uint16_t)(1u<<i);
        }
        if((c->historical_cents[i]>=0 && gp_annual_profit_blocks(value.net_cents[i],c->historical_cents[i])) ||
           gp_annual_trades_blocks(value.trades[i],c->historical_min_trades[i])) value.eligible=false;
    }
    *e=value;
    return true;
}
json_object *gp_hint_observations(const GpContract *c, const GpHintEvidence *e)
{
    GpHintPoint p=hint_point(c,e);
    json_object *j=json_object_new_object(), *years=json_object_new_array();
    if(!j || !years) {json_object_put(j);json_object_put(years);return NULL;}
    json_object_object_add(j,"schema",json_object_new_string("hh-development/2"));
    if(e->ledger_sha256[0]) json_object_object_add(j,"ledger_sha256",json_object_new_string(e->ledger_sha256));
    json_object_object_add(j,"observed_from",json_object_new_int64(e->from));
    json_object_object_add(j,"observed_until",json_object_new_int64(e->until));
    if(hh_label_profile()) json_object_object_add(j,"label_profile",json_object_new_string(hh_label_profile()));
    json_object_object_add(j,"years",years);
    for(int i=0;i<c->historical_count;i++) if(e->mask & (1u<<i)) {
        json_object *y=json_object_new_object();
        json_object_object_add(y,"year",json_object_new_int(c->historical_years[i]));
        json_object_object_add(y,"net_cents",json_object_new_int64(e->net_cents[i]));
        json_object_object_add(y,"trades",json_object_new_int64(e->trades[i]));
        if(e->dd_mask & (1u<<i)) json_object_object_add(y,"drawdown_pct",json_object_new_double(e->year_drawdown[i]));
        json_object_array_add(years,y);
    }
    json_object_object_add(j,"drawdown_pct",json_object_new_double(e->drawdown));
    json_object_object_add(j,"measured_years",json_object_new_int(json_object_array_length(years)));
    json_object_object_add(j,"target_years",json_object_new_int(c->historical_count));
    json_object_object_add(j,"complete",json_object_new_boolean(e->complete));
    if(e->runtime_ns) json_object_object_add(j,"runtime_ns",json_object_new_uint64(e->runtime_ns));
    if(e->scoring_cpu_ns) json_object_object_add(j,"scoring_cpu_ns",json_object_new_uint64(e->scoring_cpu_ns));
    if(e->costs_known) {
        json_object_object_add(j,"gross_cents",json_object_new_int64(e->gross_cents));
        json_object_object_add(j,"commission_cents",json_object_new_int64(e->fee_cents));
    }
    if(e->complete && e->mask==(1u<<c->historical_count)-1u) {
        json_object_object_add(j,"profit_deficit_ppm",json_object_new_int64((int64_t)fmin(9e18,p.profit_gap*1e6)));
        json_object_object_add(j,"trade_deficit_ppm",json_object_new_int64((int64_t)fmin(9e18,p.trades_gap*1e6)));
        json_object_object_add(j,"drawdown_excess_ppm",json_object_new_int64((int64_t)fmin(9e18,p.dd_gap*1e6)));
    }
    return j;
}

json_object *gp_development_document(const GpContract *c, const char strategy_sha[65], const GpHintEvidence *e,
                                     const char *source, const char *decision)
{
    const char *binary=mgen_runtime_binary(), *labels=hh_label_profile();
    if(!binary || !labels || strlen(strategy_sha)!=64 || strspn(strategy_sha,"0123456789abcdef")!=64 ||
       e->from<c->from || e->until>c->holdout || e->from>e->until ||
       (e->from==e->until && (strcmp(decision,"blocked") || !isfinite(e->drawdown) || e->mask)) ||
       (!e->mask && !isfinite(e->drawdown)) ||
       (strcmp(source,"exact_new") && strcmp(source,"exact_reuse") && strcmp(source,"label_import")) ||
       (strcmp(decision,"passed") && strcmp(decision,"blocked") && strcmp(decision,"unobserved"))) return NULL;

    char evaluation[65];
    mgen_evaluation_key(c,strategy_sha,evaluation);
    if(!evaluation[0]) return NULL;
    json_object *result=gp_hint_observations(c,e);
    if(!result) return NULL;
    if(!isfinite(e->drawdown)) json_object_object_del(result,"drawdown_pct");
    json_object_object_del(result,"runtime_ns");
    json_object_object_del(result,"scoring_cpu_ns");
    json_object *mask=hh_development_learning_mask(result,true);
    json_object *outcome=json_object_new_object();
    if(!mask || !outcome) {
        json_object_put(mask);json_object_put(outcome);json_object_put(result);
        return NULL;
    }
    json_object_object_add(outcome,"schema",json_object_new_string("mgen-outcome/1"));
    json_object_object_add(outcome,"data_role",json_object_new_string("development"));
    json_object_object_add(outcome,"projection",json_object_new_string("native-development/1"));
    json_object_object_add(outcome,"evaluation_key",json_object_new_string(evaluation));
    json_object_object_add(outcome,"manifest_digest",json_object_new_string(c->experiment_manifest_sha));
    json_object_object_add(outcome,"worker_binary_sha256",json_object_new_string(binary));
    json_object_object_add(outcome,"source",json_object_new_string(source));
    json_object_object_add(outcome,"local_decision",json_object_new_string(decision));
    json_object_object_add(outcome,"reusable_learning_mask",mask);
    json_object_object_add(outcome,"outcome",result);
    if(e->runtime_ns) json_object_object_add(outcome,"wall_ns",json_object_new_uint64(e->runtime_ns));
    if(e->scoring_cpu_ns) json_object_object_add(outcome,"cpu_ns",json_object_new_uint64(e->scoring_cpu_ns));
    return outcome;
}

bool gp_development_recording(void)
{
#ifdef MVGP
    return gp_lineage_enabled();
#else
    return gp_lineage_enabled() || hh_development_recording();
#endif
}

bool gp_record_development(const GpContract *c, const char strategy_sha[65], const GpHintEvidence *e,
                           const char *source, const char *decision)
{
#ifndef MVGP
    if(hh_development_recording()) hh_development_queue(strategy_sha,e,source,decision);
#endif
    if(!gp_lineage_enabled()) return true;
    json_object *outcome=gp_development_document(c,strategy_sha,e,source,decision);
    if(!outcome) return false;
    GpLineageEvent event={.engine=c->engine_id,.generation=c->generation,.context=c->evaluation_context_sha,
        .strategy=strategy_sha,.key_kind="executable",.event="development_outcome",.observation=outcome};
    bool ok=gp_lineage_write(&event,0)!=0;
    json_object_put(outcome);
    return ok;
}

static bool improves(const GpHintPoint *a,const GpHintPoint *b)
{
    return (a->mask & b->mask)==b->mask && a->profit_gap<=b->profit_gap && a->dd_gap<=b->dd_gap &&
           a->trades_gap<=b->trades_gap && a->eligible>=b->eligible && a->margin>=b->margin;
}

typedef struct GpHintPending {
    GpHintPoint point;
    json_object *descriptor, *observations, *executable;
    char id[65];
} GpHintPending;

static void drop_hint_payload(const GpHintPending *hint)
{
    json_object_put(hint->descriptor);
    json_object_put(hint->observations);
    json_object_put(hint->executable);
}

static GpHintPoint *hint_slot(GpHintPoint front[4], const GpHintPoint *point)
{
    GpHintPoint *slot=NULL;
    for(unsigned i=0;i<4;i++) {
        if(front[i].used && improves(&front[i],point)) return NULL;
        if(!slot && (!front[i].used || improves(point,&front[i]))) slot=&front[i];
    }
    if(slot) return slot;
    const GpHintPoint *leader=&front[0];
    for(unsigned i=1;i<4;i++) if(front[i].eligible>leader->eligible ||
        (front[i].eligible==leader->eligible && front[i].margin>leader->margin)) leader=&front[i];
    for(unsigned i=0;i<4;i++) if(&front[i]!=leader && (!slot || front[i].margin<slot->margin)) slot=&front[i];
    return !point->eligible && (point->margin<=slot->margin || slot->eligible) ? NULL : slot;
}

static HhSubmitResult submit_hint(MgenHints *hub, GpHintPoint front[4], GpHintPoint *slot, const GpHintPending *hint)
{
    const HhSubmitResult result=hh_offer(hub,hint->descriptor,hint->id,hint->point.margin,
        hint->point.eligible,hint->observations,hint->executable);
    if(result==HH_SUBMIT_QUEUED || result==HH_SUBMIT_DUPLICATE) {
        for(unsigned i=0;i<4;i++) if(front[i].used && improves(&hint->point,&front[i])) front[i].used=false;
        *slot=hint->point;
    }
    return result;
}

#ifdef MVGP
static void forget_pending_hint(MgenHints *hub,unsigned family)
{
    GpHintPending *hint=hub->pending[family];
    drop_hint_payload(hint);
    free(hint);
    hub->pending[family]=NULL;
    hub->pending_count--;
}

void gp_hint_clear_pending(MgenHints *hub)
{
    for(unsigned family=0;family<GP_BRANCHES*3;family++)
        if(hub->pending[family]) forget_pending_hint(hub,family);
}

void gp_hint_retry(MgenHints *hub,GpHintBook *book)
{
    if(!hub->pending_count) return;
    const int64_t now=time(NULL);
    if(now<hub->retry_after) return;
    for(unsigned checked=0;checked<GP_BRANCHES*3;checked++) {
        const unsigned family=hub->retry_cursor;
        hub->retry_cursor=(family+1)%(GP_BRANCHES*3);
        GpHintPending *hint=hub->pending[family];
        if(!hint) continue;
        GpHintPoint *front=book->front[family/3][family%3], *slot=hint_slot(front,&hint->point);
        if(!slot || submit_hint(hub,front,slot,hint)!=HH_SUBMIT_RETRY)
            forget_pending_hint(hub,family);
        else hub->retry_after=now+1;
        return;
    }
}

static bool defer_hint(MgenHints *hub,unsigned family,const GpHintPending *hint)
{
    GpHintPending *pending=hub->pending[family];
    if(pending) {
        if(!improves(&hint->point,&pending->point)) return false;
        drop_hint_payload(pending);
    } else {
        pending=malloc(sizeof *pending);
        if(!pending) return false;
        hub->pending[family]=pending;
        hub->pending_count++;
    }
    *pending=*hint;
    return true;
}
#endif

void gp_hint_publish(MgenHints *hub, GpHintBook *book, const GpContract *c, const GpGenome *g, const GpHintEvidence *e, const char *const parent[3])
{
    if(hh_legacy(hub)) {
        if(e->eligible) {
            const int64_t margin=gp_hint_margin(c,e);
            json_object *descriptor=margin>=0?gp_descriptor(g):NULL;
            if(descriptor) hh_offer(hub,descriptor,NULL,margin,true,NULL,NULL);
            json_object_put(descriptor);
        }
        return;
    }
    if(!hub->exchange || !e->mask || !isfinite(e->drawdown)) return;
    const unsigned branch=gp_genome_branch(g);
    GpHintPending hint={.point=hint_point(c,e)};
    GpHintPoint *front=book->front[branch][g->direction], *slot=hint_slot(front,&hint.point);
    if(!slot) return;
    GpFinalPlan plan;
    if(!gp_prepare_final(c,g,&plan)) return;
    hint.executable=mgen_final_key(plan.bytes,plan.size,&plan.risk,hint.id) ?
        mgen_hint_executable(plan.bytes,plan.size,&plan.risk) : NULL;
    free(plan.bytes);
    if(!hint.executable) return;
    hint.descriptor=gp_descriptor(g);
    hint.observations=gp_hint_observations(c,e);
    if(hint.descriptor && hint.observations) {
        if(parent) {
            json_object_object_add(hint.observations,"parent_strategy_id",json_object_new_string(parent[0]));
            json_object_object_add(hint.observations,"parent_offer_id",json_object_new_string(parent[1]));
            json_object_object_add(hint.observations,"attempt_id",json_object_new_string(parent[2]));
        }
        const HhSubmitResult result=submit_hint(hub,front,slot,&hint);
#ifdef MVGP
        if(result==HH_SUBMIT_RETRY && defer_hint(hub,branch*3+g->direction,&hint)) return;
#else
        (void)result;
#endif
    }
    drop_hint_payload(&hint);
}
