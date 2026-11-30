#ifndef MVGP_WORKER_CONFIG_H
#define MVGP_WORKER_CONFIG_H

#include <arpa/inet.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    char center_host[INET_ADDRSTRLEN];
    uint16_t center_port, hints_port;
    char worker_id[2];
    char token[65];
    char outbox[PATH_MAX];
    char cost_log[PATH_MAX];
} MvgpWorkerConfig;

extern MvgpWorkerConfig mvgp_worker_config;

bool mvgp_worker_config_load(const char *path, const char *state_directory);

#endif
