#define _POSIX_C_SOURCE 200809L
#include "mgen2.h"
#include "mgen-engine.h"
#include "mgen-rpc-client.h"
#include "mgen-rpc-worker.h"
#include "mvgp-worker-config.h"
#ifdef MVGP
#include "mgen-execution-archive.h"
#endif

enum { RESPONSE_LIMIT = 128 * 1024 };

bool mgen_worker_rpc_init(MgenWorkerRpc *client, unsigned engine, const char *token)
{
    if(!client || engine < 1 || (engine > 4 && engine != MVGP_WIRE_ENGINE) || !token || !*token ||
       strlen(token) >= sizeof(client->token)) return false;
    *client = (MgenWorkerRpc){.engine = (uint8_t)engine};
    strcpy(client->token, token);
    return true;
}

static char *request(const MgenWorkerRpc *client, unsigned op, const char *json, size_t size,
                     size_t limit, unsigned timeout, size_t *received, long *status)
{
    unsigned returned = 0;
    uint8_t flags = 0;
#ifdef MVGP
    char *compressed = NULL;
    size_t compressed_size;
    if(op == MGEN_RPC_OP_STATUS && client->engine == MVGP_WIRE_ENGINE && !gp_stopping &&
       size >= 1024 && size <= MGEN_RPC_MVGP_STATUS_MAX_BYTES)
        compressed = mgen_archive_gzip_payload(json, size, &compressed_size);
    if(compressed) {
        json = compressed;
        size = compressed_size;
        flags = MGEN_ARCHIVE_FLAG_GZIP;
    }
#endif
    char *response = mgen_rpc_request(mvgp_worker_config.center_host, mvgp_worker_config.center_port,
        (uint8_t)op, client->engine, flags,
        client->token, json, size, limit, (int)timeout, &gp_stopping, received, &returned);
#ifdef MVGP
    free(compressed);
#endif
    *status = returned;
    return response;
}

char *gp_fetch_release_contract(const MgenWorkerRpc *client, size_t *size, long *status)
{
    char *reply = request(client, MGEN_RPC_OP_CONTRACT, "{}", 2, 1024 * 1024, 20000, size, status);
    if(*status == 200 && reply && *size) return reply;
    free(reply);
    return NULL;
}

long mgen_worker_rpc_post(const MgenWorkerRpc *client, unsigned op, const char *json, size_t size)
{
    size_t received;
    long status;
    free(request(client, op, json, size, RESPONSE_LIMIT, 25000, &received, &status));
    return status;
}

bool mgen_worker_rpc_accepted(const MgenWorkerRpc *client, unsigned op, const char *json, size_t size, long *status)
{
    size_t received;
    char *reply = request(client, op, json, size, RESPONSE_LIMIT, 25000, &received, status);
    json_object *receipt = *status >= 200 && *status < 300 && reply
        ? json_tokener_parse(reply) : NULL;
    json_object *accepted = json_object_object_get(receipt, "accepted");
    const bool ok = json_object_is_type(accepted, json_type_boolean) && json_object_get_boolean(accepted);
    json_object_put(receipt);
    free(reply);
    return ok;
}
