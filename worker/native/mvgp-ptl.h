#ifndef MVGP_PTL_H
#define MVGP_PTL_H

#include <json-c/json.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define MVGP_PTL_RULE_REVISION "mvgp-ptl/3"

static inline bool mvgp_ptl_approved_event(json_object *event, const char *state)
{
    json_object *revision = json_object_object_get(event, "ptl_rule_revision");
    return state && !strcmp(state, "passed") && json_object_is_type(revision, json_type_string) &&
           json_object_get_string_len(revision) == sizeof(MVGP_PTL_RULE_REVISION) - 1 &&
           !strcmp(json_object_get_string(revision), MVGP_PTL_RULE_REVISION);
}

#endif
