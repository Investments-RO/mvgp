#ifndef MGEN_HINTS_CORE_H
#define MGEN_HINTS_CORE_H

#include <stdbool.h>
#include <json-c/json.h>

#include "mgen-hints-archive.h"

struct event_base;
typedef struct HhCore HhCore;

typedef struct {
    void *context;
    bool (*writable)(void *context);
    bool (*send)(void *context, const char *frame);
    void (*close)(void *context);
} HhTransport;

HhCore *hh_core_new(struct event_base *base,bool operational,const char *relay_binary);
void hh_core_free(HhCore *core);
bool hh_core_session(const HhCore *core, unsigned worker, const char *session);
int hh_core_subscribe(HhCore *core, HhTransport transport, unsigned worker, const char *scope,
                      const char *const fields[], json_object *authorization, void **stream, char welcome[448]);
void hh_core_disconnect(void *stream);
void hh_core_drained(void *stream);
int hh_core_post(HhCore *core, unsigned worker, unsigned kind, const char *body, size_t length, json_object **reply);

#endif
