#define _GNU_SOURCE
#define MGEN_FINAL_EXECUTOR
#include "mvgp-embedded-final.h"
#include "market-cache.h"
#include "executor-ipc.h"
#include "mgen-final-client.h"
#include "mgen-engine.h"
#include "lab-monte-carlo.h"
#include "mgen2-cpu.h"
#include "mvgp-gpu.h"
#include "mvgp-ptl.h"
#include <malloc.h>
#include "mgen-execution-archive.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <sys/random.h>
#include <time.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error The Lab executor requires a little-endian host.
#endif


static atomic_bool commission_reported;
static uint64_t attempt_namespace[2];
static atomic_uint_fast64_t attempt_number;
enum FinalInterruption { FINAL_UNINTERRUPTED, FINAL_STOP_REQUESTED };
static _Thread_local enum FinalInterruption final_interruption;
static bool worker_connected(void)
{
    if(final_interruption != FINAL_UNINTERRUPTED) return false;
    if(gp_stopping) final_interruption = FINAL_STOP_REQUESTED;
    return final_interruption == FINAL_UNINTERRUPTED;
}

static bool shadow_time_available(void)
{
    return worker_connected();
}

static bool add_owned_field(json_object *object, const char *field, json_object *value)
{
    if(!value) return false;
    if(object && !json_object_object_add(object, field, value)) return true;
    json_object_put(value);
    return false;
}

static bool add_proof_field(json_object *object, const char *field, const char *value)
{
    return value && add_owned_field(object, field, json_object_new_string(value));
}

static bool add_execution_proof(json_object *provenance, const GpContract *contract, const GpMarket *market,
                                const void *program, size_t size, const char *strategy_sha,
                                const char *evaluation_key)
{
    char program_sha[65];
    gp_sha256(program, size, program_sha);
    return add_proof_field(provenance, "hourly_sha256", contract->hourly_sha) &&
           add_proof_field(provenance, "hourly_payload_sha256", market->hourly_payload_sha) &&
           add_proof_field(provenance, "evaluator_binary_sha256", mgen_runtime_binary()) &&
           add_proof_field(provenance, "program_sha256", program_sha) &&
           add_proof_field(provenance, "strategy_sha256", strategy_sha) &&
           add_proof_field(provenance, "evaluation_context_id", contract->evaluation_context_sha) &&
           add_proof_field(provenance, "evaluation_key", evaluation_key);
}

static bool add_selection_feedback(const GpContract *contract, json_object *report, json_object *reserved)
{
    json_object *net = json_object_object_get(reserved, "net_profit_cents");
    if(!json_object_is_type(net, json_type_int) || !mgen_selection_window(contract)) return true;
    int64_t reward = json_object_get_int64(net);
    json_object *feedback = json_object_new_object();
    if(!feedback) return false;
    if(!add_owned_field(feedback, "net_sign", json_object_new_int((reward > 0) - (reward < 0))) ||
       !add_owned_field(feedback, "reward_cents", json_object_get(net))) {
        json_object_put(feedback);
        return false;
    }
    return add_owned_field(report, "selection_feedback", feedback);
}


static bool initialize_attempt_namespace(uint64_t values[2])
{
    const size_t size = sizeof(uint64_t) * 2;
    ssize_t n;
    do n = getrandom(values, size, 0);
    while(n < 0 && errno == EINTR);
    return n == (ssize_t)size;
}

static bool clock_ns(clockid_t id, uint64_t *value)
{
    struct timespec time;
    if(clock_gettime(id, &time) != 0) return false;
    *value = (uint64_t)time.tv_sec * UINT64_C(1000000000) + (uint64_t)time.tv_nsec;
    return true;
}

static LabRisk final_risk(const MgenFinalRequest *request)
{
    return (LabRisk){ .max_lot = request->max_lot, .fixed_lot = request->fixed_lot, .risk_pct = request->risk_pct,
        .stop_points = request->stop_points, .target_points = request->target_points,
        .stop_atr_multiple = request->stop_atr_multiple, .target_r_multiple = request->target_r_multiple };
}

static const char *evaluate_final(const GpContract *contract, const GpMarket *market, const MgenFinalRequest *request,
                                  const unsigned char *program, size_t size, json_object *source, json_object *attestation,
                                  const char strategy_sha[65], const char evaluation_key[65], const char work_id[65],
                                  char attempt[64], MgenFinalResult *result_out, json_object **report_out, MgenFinalVerdict *verdict)
{
    snprintf(attempt, 64, "%016" PRIx64 "%016" PRIx64 ".%" PRIuFAST64,
             attempt_namespace[0], attempt_namespace[1], atomic_fetch_add(&attempt_number, 1));
    GpDevelopment progress = {0};
    GpValidationGate gate = GP_GATE_ERROR;
    MgenFinalResult result = {0};
    const bool attested = request->protocol_version == MGEN_FINAL_PROTOCOL;
    const LabRisk risk = final_risk(request);
    json_object *event = NULL;
    json_object *report = NULL, *reserved = NULL;
    const char *error = NULL;
    bool measured = false;
    bool retained = false;
    MvgpDrawdownObservation observation = {0};
    uint64_t start = 0, cpu_start = 0, end = 0, cpu_end = 0;
    bool report_complete = false;
    LabPlan *plan = lab_plan_prepare(program, size);
    if(!plan) {
        error = "The final validation plan could not be prepared.";
        goto finish;
    }
    if(attested && !mgen_reserve_history(request, contract)) {
        error = "Could not reserve the final history window.";
        goto finish;
    }
    bool timed = clock_ns(CLOCK_MONOTONIC, &start) && clock_ns(CLOCK_THREAD_CPUTIME_ID, &cpu_start);
    report = mvgp_validate_plan(contract, market, plan, &risk, &gate, &progress,
                                result.family, worker_connected, &observation);
    enum FinalInterruption interrupted = final_interruption;
    const double applied_commission = lab_plan_orders(plan).commission_per_side;
    reserved = json_object_get(json_object_object_get(report, "holdout"));
    measured = timed && clock_ns(CLOCK_MONOTONIC, &end) && clock_ns(CLOCK_THREAD_CPUTIME_ID, &cpu_end) &&
               end >= start && cpu_end >= cpu_start;
    if(!measured) {
        error = "Could not seal validation attempt.";
        goto finish;
    }
    if(interrupted == FINAL_STOP_REQUESTED) {
        error = "Final validation interrupted by executor stop."; goto finish;
    }
    if(!report || (unsigned)gate >= GP_GATE_COUNT) {
        error = "The native executor could not complete final validation.";
        goto finish;
    }
    if(applied_commission != contract->commission_per_side) {
        error = "The final validation plan used a different commission from the active contract.";
        goto finish;
    }
    if(!atomic_load(&commission_reported) && !atomic_exchange(&commission_reported, true))
        fprintf(stderr, "Final execution pid=%ld policy_digest=%s commission_per_side=%.15g\n",
                (long)getpid(), contract->policy_digest, applied_commission);
    result.gate = gate;
    result.years_passed = progress.years_passed;
    result.shortfall_cents = progress.shortfall_cents;
    retained = gate == GP_GATE_PASSED;
    if(!add_owned_field(report, "ptl_rule_revision", json_object_new_string(MVGP_PTL_RULE_REVISION)) ||
       !add_owned_field(report, "ptl_eligible", json_object_new_boolean(retained)) ||
       (gate == GP_GATE_PASSED &&
        !add_owned_field(report, "publication_eligible", json_object_new_boolean(retained)))) {
        error = "Could not encode publication eligibility.";
        goto finish;
    }
    json_object *provenance = json_object_object_get(report, "provenance");
    json_object *work = json_object_new_object();
    if(work && !json_object_object_add(report, "work", work)) {
        json_object_object_add(work, "wall_ns", json_object_new_uint64(end-start));
        json_object_object_add(work, "cpu_ns", json_object_new_uint64(cpu_end-cpu_start));
        if((!attested || (add_proof_field(work, "work_id", work_id) &&
            add_proof_field(provenance, "worker_binary_sha256", json_object_get_string(json_object_object_get(attestation, "worker_binary_sha256"))) &&
            add_owned_field(provenance, "manifest_digest", json_object_new_string_len(request->manifest, sizeof(request->manifest))))) &&
           add_proof_field(work, "attempt_id", attempt) &&
           add_execution_proof(provenance, contract, market, program, size, strategy_sha, evaluation_key) &&
           (request->protocol_version == MGEN_FINAL_PROTOCOL_WITHOUT_SELECTION || !strcmp(request->engine_id,"mgen1") ||
            add_selection_feedback(contract, report, reserved)) &&
           (!attested || (mgen_result_payload_valid(report) &&
                         add_proof_field(report, "result_contract", MGEN_RESULT_CONTRACT_SCHEMA)))) {
            mvgp_observe_drawdown(contract, market, plan, &risk, &observation, report, shadow_time_available);
            report_complete = true;
        }
    } else json_object_put(work);
    if(!report_complete
       || !mgen_final_embedded_verdict(contract, &result, report, verdict)
    ) {
        error = "The native validation report could not be encoded.";
        goto finish;
    }
finish:
    free(observation.ledger);
    lab_plan_free(plan);
    const char *state = error ? "error" : gate == GP_GATE_PASSED ? "passed" :
                        gate == GP_GATE_INCONCLUSIVE ? "inconclusive" : "rejected";
    if(!error && retained) {
        event = mgen_archive_admit(request, contract, attempt, strategy_sha, evaluation_key,
            program, size, &risk, source, work_id, attestation);
        if(!event || !add_owned_field(event, "ptl", json_object_new_boolean(true)) ||
           !add_owned_field(event, "catalog", json_object_new_boolean(true)) ||
           !add_owned_field(event, "ptl_rule_revision", json_object_new_string(MVGP_PTL_RULE_REVISION)))
            error = "Could not persist the retained strategy.";
        else verdict->publication_event = json_object_get(event);
    }
    json_object_put(reserved);
    json_object_put(event);
    if(error) {
        json_object_put(report);
        return error;
    }
    *result_out = result;
    *report_out = report;
    return NULL;
}

bool mvgp_final_start(const GpContract *contract, const GpMarket *market)
{
    if(!market->cache || !market->history.count || !market->holdout.count) return false;
    for(size_t i = 0; i < contract->fold_count; i++)
        if(!market->training[i].count || !market->oos[i].count) return false;
    if(!initialize_attempt_namespace(attempt_namespace) || !mgen_archive_open()) return false;
    fprintf(stderr, "Embedded final evaluator rules_sha256=%s policy_digest=%s\n", contract->rules_sha256, contract->policy_digest);
    return true;
}

bool mvgp_final_validate_embedded(const GpContract *contract, const GpMarket *market,
                                  const void *program, size_t size, const LabRisk *risk,
                                  json_object *source, MgenFinalVerdict *verdict)
{
    *verdict = (MgenFinalVerdict){.gate = GP_GATE_ERROR};
    final_interruption = FINAL_UNINTERRUPTED;
    if(!worker_connected() || !json_object_is_type(source, json_type_object) ||
       !size || size > MAX_PAYLOAD - sizeof(MgenFinalRequest)) return false;

    char strategy_sha[65], evaluation_key[65], work_id[65], attempt[64];
    const MgenFinalRequest request = mgen_final_request(contract, risk);
    const char *binary = mgen_runtime_binary();
    if(!binary || !mgen_final_key(program, size, risk, strategy_sha)) return false;
    mgen_evaluation_key(contract, strategy_sha, evaluation_key);
    mgen_work_id(contract->engine_id, contract->generation, contract->experiment_manifest_sha, evaluation_key, binary, work_id);

    json_object *attestation = json_object_new_object();
    if(!attestation) return false;
    if(!add_proof_field(attestation, "worker_binary_sha256", binary)) {
        json_object_put(attestation);
        return false;
    }
    MgenFinalResult result;
    json_object *report = NULL;
    const char *error = evaluate_final(contract, market, &request, program, size, source, attestation,
                                       strategy_sha, evaluation_key, work_id, attempt, &result, &report, verdict);
    json_object_put(attestation);
    json_object_put(report);
    if(error) {
        json_object_put(verdict->report);
        json_object_put(verdict->publication_event);
        *verdict = (MgenFinalVerdict){.gate = GP_GATE_ERROR};
        if(!gp_stopping) fprintf(stderr, "%s\n", error);
        return false;
    }
    return true;
}

bool mvgp_final_publish_embedded(const MgenFinalVerdict *verdict, MvgpPtlOrigin origin, const char *operation)
{
    const char *family = json_object_get_string(json_object_object_get(verdict->report, "execution_family"));
    MgenFinalResult result = {.gate = verdict->gate};
    if(verdict->gate != GP_GATE_PASSED || !verdict->publication_event || !family || strlen(family) != 64) return false;
    static const char *const origins[] = {
        [MVGP_PTL_ORIGIN_OUTSIDE] = "outside",
        [MVGP_PTL_ORIGIN_CONTROL] = "control",
        [MVGP_PTL_ORIGIN_GUIDED] = "guided",
        [MVGP_PTL_ORIGIN_PAIRED_CONTROL] = "control",
        [MVGP_PTL_ORIGIN_PAIRED_GUIDED] = "guided",
        [MVGP_PTL_ORIGIN_BOTH] = "both",
    };
    if((unsigned)origin > MVGP_PTL_ORIGIN_BOTH) return false;
    if(origin != MVGP_PTL_ORIGIN_UNKNOWN &&
       (!add_proof_field(verdict->publication_event, "proposal_origin", origins[origin]) ||
        !add_owned_field(verdict->publication_event, "proposal_origin_paired",
                         json_object_new_boolean(origin >= MVGP_PTL_ORIGIN_PAIRED_CONTROL)))) return false;
    if(operation && *operation && (origin == MVGP_PTL_ORIGIN_UNKNOWN ||
       !add_proof_field(verdict->publication_event, "proposal_operator", operation))) return false;
    memcpy(result.family, family, sizeof(result.family));
    return mgen_archive_finish(verdict->publication_event, "passed", verdict->report,
                               json_object_object_get(verdict->report, "holdout"), NULL, &result);
}

