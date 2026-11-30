#ifndef MGEN1_JSON_H
#define MGEN1_JSON_H
#include <json-c/json.h>
#include <stdbool.h>
json_object *mgen1_parse_json_object(const void *data, size_t size, int depth);
char *mgen1_canonical(json_object *value);
char *mgen1_canonical_utf8(json_object *value);
char *mgen1_ordered_json(json_object *value);
bool mgen1_sha256(const char *data, size_t size, char hex[65]);
bool mgen1_digest(json_object *value, char hex[65]);
bool mgen1_signal_digest(json_object *signal,char hex[65]);
#endif
