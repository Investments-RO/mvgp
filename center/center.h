#ifndef MVGP_CENTER_H
#define MVGP_CENTER_H

#include <event2/event.h>
#include <json-c/json.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <sqlite3.h>
#include <stdint.h>

enum { CENTER_WORKERS = 4, CENTER_TOKEN_SIZE = 65 };

typedef struct {
    struct in_addr address;
    uint16_t rpc_port, hints_port;
    char keys[CENTER_WORKERS][CENTER_TOKEN_SIZE];
    json_object *config, *bundle, *contract, *manifest, *profile, *split;
    const char *market, *state, *generation, *manifest_id, *minutes, *signal;
    int64_t minute_bytes;
} CenterConfig;

typedef struct {
    sqlite3 *db;
    const CenterConfig *config;
} CenterStore;

typedef struct CenterHints CenterHints;

const char *center_text(json_object *object, const char *key);
bool center_equal(const char *left, const char *right);
bool center_uuid(const char *text);
bool center_count(json_object *object, const char *key, int64_t *out);
bool center_config_load(CenterConfig *config, const char *path);
void center_config_free(CenterConfig *config);
bool center_path(char *output, size_t capacity, const char *root, const char *name);
int center_market_file(const CenterConfig *config, const char *digest, int64_t *size);

bool center_store_prepare(const CenterConfig *config);
bool center_store_open(CenterStore *store, const CenterConfig *config, bool writable);
void center_store_close(CenterStore *store);
bool center_store_print(CenterStore *store, const char *view);
json_object *center_store_request(CenterStore *store, unsigned worker, unsigned operation,
    bool compressed, json_object *event, unsigned *status);

bool center_hints_prepare(void);
CenterHints *center_hints_start(struct event_base *base, const CenterConfig *config, bool *failed);
void center_hints_stop(CenterHints *hints);

#endif
