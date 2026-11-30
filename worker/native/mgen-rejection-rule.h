#ifndef MGEN_REJECTION_RULE_H
#define MGEN_REJECTION_RULE_H

#include <json-c/json.h>
#include <stdbool.h>
#include <string.h>

static inline bool mgen_rejection_rule_valid(const char *code)
{
    if (!code || *code < 'a' || *code > 'z' || strlen(code) > 128) return false;
    bool previous_dot = false;
    for (const char *at = code; *at; ++at) {
        bool dot = *at == '.';
        if (dot ? previous_dot : !((*at >= 'a' && *at <= 'z') || (*at >= '0' && *at <= '9') || *at == '_'))
            return false;
        previous_dot = dot;
    }
    return !previous_dot;
}

static inline const char *mvgp_ptl_reason_field(const char *state)
{
    if (state && !strcmp(state, "rejected")) return "rejection_rule";
    if (state && !strcmp(state, "inconclusive")) return "execution_status";
    return NULL;
}

#endif
