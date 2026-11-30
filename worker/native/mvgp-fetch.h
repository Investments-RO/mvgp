#ifndef MVGP_FETCH_H
#define MVGP_FETCH_H

#include "mvgp-worker-config.h"

#include <signal.h>
#include <stdio.h>

char *mvgp_fetch_contract(const MvgpWorkerConfig *config, size_t *size,
                          const volatile sig_atomic_t *stopping);
bool mvgp_fetch_market(const MvgpWorkerConfig *config, const char *digest, FILE *output,
                       const volatile sig_atomic_t *stopping);
bool mvgp_market_matches(const char *file, const char *digest, const volatile sig_atomic_t *stopping);

#endif
