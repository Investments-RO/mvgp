#ifndef MGEN2_DISCOVERY_H
#define MGEN2_DISCOVERY_H

#include "mgen2.h"

typedef struct GpDiscovery GpDiscovery;

GpDiscovery *gp_discovery_open(uint64_t evaluated);
void gp_discovery_close(GpDiscovery *store);
bool gp_ledger_key(json_object *report, char key[65]);
void gp_discovery_scored(GpDiscovery *store);
uint64_t gp_discovery_total(GpDiscovery *store);
bool gp_discovery_qualified(GpDiscovery *store, const char keys[][65], size_t qualified);
bool gp_discovery_annual(GpDiscovery *store, const char key[65]);
json_object *gp_discovery_metrics(GpDiscovery *store);

#endif
