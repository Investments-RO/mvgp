#ifndef MGEN_RULE_COUNTERS_H
#define MGEN_RULE_COUNTERS_H

#include <stdbool.h>
#include <stdint.h>
#include <json-c/json.h>

typedef enum {
#define MGEN_COUNTER(id, key, label, detail, stage) id,
#define MGEN_REASON(key, legacy, label)
#define MGEN_GATE(id, key, label, decision)
#define MGEN_ANNUAL(name, key, policy, label, detail)
#include "mgen-counter-catalog.inc"
#undef MGEN_COUNTER
#undef MGEN_REASON
#undef MGEN_GATE
#undef MGEN_ANNUAL
    MGEN_RULE_COUNT
} MgenRuleId;

bool mgen_rule_counters_start(const char *engine, const char *token, const char *generation, const char *manifest);
void mgen_rule_count(MgenRuleId rule);
void mgen_rule_count_generated(uint64_t count);
void mgen_rule_count_year(unsigned year);
void mgen_rule_count_trade_year(unsigned year);
void mgen_rule_pass_year(unsigned year);
void mgen_rule_pass_trade_year(unsigned year);
void mgen_rule_pass_drawdown(void);
void mgen_rule_count_local_passed(void);
void mgen_rule_count_shadow(const char *rule, const char *status);
void mgen_rule_count_final(json_object *report);
void mgen_rule_counters_stop(void);

#endif
