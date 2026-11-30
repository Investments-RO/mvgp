#ifndef MGEN_RPC_WORKER_H
#define MGEN_RPC_WORKER_H

#include "mgen-rpc-ops.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char token[256];
    uint8_t engine;
} MgenWorkerRpc;

bool mgen_worker_rpc_init(MgenWorkerRpc *client, unsigned engine, const char *token);
char *gp_fetch_release_contract(const MgenWorkerRpc *client, size_t *size, long *status);
long mgen_worker_rpc_post(const MgenWorkerRpc *client, unsigned op, const char *json, size_t size);
bool mgen_worker_rpc_accepted(const MgenWorkerRpc *client, unsigned op, const char *json, size_t size, long *status);

#endif
