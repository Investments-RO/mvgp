#ifndef MGEN_HINTS_CATALOG_H
#define MGEN_HINTS_CATALOG_H

#include <json-c/json.h>
#include <math.h>
#include <openssl/sha.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { HH_CATALOG_SIZE = 1024, HH_LIVE_DEVELOPMENT_ROWS = 768, HH_MAX_YEARS = 32 };
#define MGEN_LSTM_TELEMETRY_SCHEMA "mgen-lstm-telemetry/1"
#define HH_LINEAGE_PROTOCOL "hh-local-operations/2"
#define HH_TRAINING_EFFECT "mgen-training-effect/2"
#define HH_LINEAGE_STATE "hh-lineage-state/1"
enum { HH_TRAINING_IMAGE_MAX = 393216 };

static inline char hh_offer_net_band(double net, double magnitude)
{
    return (char)('e' + (magnitude > 0 ? lround(4. * net / magnitude) : 0));
}

static inline unsigned hh_offer_activity_band(json_object *years)
{
    uint64_t trades = 0;
    for(size_t i = 0; i < json_object_array_length(years); i++) {
        uint64_t closed = json_object_get_uint64(json_object_object_get(json_object_array_get_idx(years, i), "trades"));
        if(closed > UINT64_MAX - trades) return 64;
        trades += closed;
    }
    return trades ? 64u - (unsigned)__builtin_clzll(trades) : 0u;
}

static inline unsigned hh_offer_risk_band(json_object *development)
{
    return json_object_get_int64(json_object_object_get(development, "drawdown_excess_ppm")) > 0 ? 1u : 0u;
}

static inline bool mgen_context_key(const void *input, size_t size, char key[65])
{
    static const char digits[] = "0123456789abcdef";
    unsigned char digest[SHA256_DIGEST_LENGTH];
    if(!SHA256(input, size, digest)) return false;
    for(size_t i = 0; i < sizeof(digest); i++) {
        key[2*i] = digits[digest[i] >> 4];
        key[2*i+1] = digits[digest[i] & 15];
    }
    key[64] = 0;
    return true;
}

static inline bool mgen_executable_key(const void *plan, size_t size, const double risk[7], char key[65])
{
    _Static_assert(sizeof(double) == sizeof(uint64_t), "64-bit strategy risk encoding");
    unsigned char input[SHA256_DIGEST_LENGTH + 7*sizeof(uint64_t)];
    if(!plan || !size || !SHA256(plan, size, input)) return false;
    for(size_t i = 0; i < 7; i++) {
        double value = risk[i] == 0.0 ? 0.0 : risk[i];
        uint64_t bits;
        if(!isfinite(value)) return false;
        memcpy(&bits, &value, sizeof(bits));
        for(unsigned j = 0; j < 8; j++) input[SHA256_DIGEST_LENGTH + 8*i+j] = (unsigned char)(bits >> (8*j));
    }
    return mgen_context_key(input, sizeof(input), key);
}

static inline bool mgen_context_evaluation_key(const char context[65], const char strategy[65], char key[65])
{
    char pair[128];
    memcpy(pair, context, 64);
    memcpy(pair + 64, strategy, 64);
    return mgen_context_key(pair, sizeof(pair), key);
}

static inline bool hh_mask_observation(json_object *mask, size_t index, const char *name, bool verify)
{
    if(verify) {
        json_object *observation = json_object_array_get_idx(mask, index);
        size_t length = strlen(name);
        return json_object_is_type(observation, json_type_string) &&
            (size_t)json_object_get_string_len(observation) == length &&
            !memcmp(json_object_get_string(observation), name, length);
    }
    json_object *observation = json_object_new_string(name);
    if(observation && json_object_array_add(mask, observation) == 0) return true;
    json_object_put(observation);
    return false;
}

static inline bool hh_development_mask_fields(json_object *development, bool annual_drawdown, json_object *mask, bool verify)
{
    json_object *years = json_object_object_get(development, "years");
    if(!json_object_is_type(years, json_type_array) || !json_object_is_type(mask, json_type_array)) return false;
    size_t index = 0;
    if(json_object_object_get(development, "drawdown_pct") &&
        !hh_mask_observation(mask, index++, "development.max_drawdown", verify)) return false;
    const char *const fields[] = {"net_cents", "trades", "drawdown_pct"};
    const char *const metrics[] = {"annual_profit", "annual_trades", "annual_drawdown"};
    for(size_t i = 0; i < json_object_array_length(years); i++) {
        json_object *row = json_object_array_get_idx(years, i);
        for(unsigned j = 0; j < (annual_drawdown ? 3u : 2u); j++) if(json_object_object_get(row, fields[j])) {
            char name[64];
            snprintf(name, sizeof(name), "development.%s.%d", metrics[j],
                     json_object_get_int(json_object_object_get(row, "year")));
            if(!hh_mask_observation(mask, index++, name, verify)) return false;
        }
    }
    return !verify || (index && index == json_object_array_length(mask));
}

static inline json_object *hh_development_learning_mask(json_object *development, bool annual_drawdown)
{
    json_object *mask = json_object_new_array();
    if(hh_development_mask_fields(development, annual_drawdown, mask, false)) return mask;
    json_object_put(mask);
    return NULL;
}

static inline bool hh_development_learning_mask_matches(json_object *development, bool annual_drawdown, json_object *mask)
{
    return hh_development_mask_fields(development, annual_drawdown, mask, true);
}

static inline bool hh_expression_units(json_object *node,unsigned depth,int *units)
{
    if(depth>48 || !json_object_is_type(node,json_type_object)) return false;
    json_object *feature=json_object_object_get(node,"feature"),*value=json_object_object_get(node,"value");
    json_object *operation=json_object_object_get(node,"op"),*args=json_object_object_get(node,"args");
    if(feature) {
        if(value || operation || args || !json_object_is_type(feature,json_type_string)) return false;
        const char *name=json_object_get_string(feature);
        if((size_t)json_object_get_string_len(feature)!=strlen(name) ||
           (strcmp(name,"open") && strcmp(name,"high") && strcmp(name,"low") && strcmp(name,"close"))) return false;
        *units=1;
        return true;
    }
    if(value) {
        if(operation || args || (!json_object_is_type(value,json_type_double) && !json_object_is_type(value,json_type_int)) ||
           !(fabs(json_object_get_double(value))<=1e15)) return false;
        *units=0;
        return true;
    }
    if(!json_object_is_type(operation,json_type_string) || !json_object_is_type(args,json_type_array)) return false;
    const char *op=json_object_get_string(operation);
    if((size_t)json_object_get_string_len(operation)!=strlen(op)) return false;
    const size_t arity=json_object_array_length(args);
    if(arity<1 || arity>2) return false;
    int left,right;
    if(!hh_expression_units(json_object_array_get_idx(args,0),depth+1,&left)) return false;
    if(!strcmp(op,"Abs")) { *units=left; return arity==1; }
    if(arity!=2) return false;
    bool variance=!strcmp(op,"Var"),deviation=!strcmp(op,"Std");
    if(variance || deviation || !strcmp(op,"Ref") || !strcmp(op,"Mean") || !strcmp(op,"Delta") ||
       !strcmp(op,"Max") || !strcmp(op,"Min") || !strcmp(op,"Sum")) {
        json_object *bars=json_object_array_get_idx(args,1);
        int64_t period=json_object_get_int64(bars);
        if(!json_object_is_type(bars,json_type_int) || period>(int64_t)1000 || period<(variance || deviation?2:1)) return false;
        *units=variance?left*2:left;
    } else {
        if(!hh_expression_units(json_object_array_get_idx(args,1),depth+1,&right)) return false;
        if(!strcmp(op,"Mul")) *units=left+right;
        else if(!strcmp(op,"Div")) *units=left-right;
        else if(!strcmp(op,"Greater") || !strcmp(op,"Less") || !strcmp(op,"Add") || !strcmp(op,"Sub")) {
            if(left!=right) return false;
            *units=left;
        } else return false;
    }
    return *units>-64 && *units<64;
}

static inline int hh_catalog_text(char *out, size_t size, int aq, const char *signal, const char *labels, int version)
{
    return snprintf(out, size,
        "hh-catalog/%d;%s;executable=LABP;data=%s-closed,M1-bid-ask;money=USD-cent;fee=per-fill;"
        "rule=entry,exit;signal=%s;side=long,short,both;units=price-power,ratio;Greater=max;Less=min;"
        "subtree=Abs,Ref,Mean,Delta,Greater,Less,Add,Sub,Mul,Div;observation=hh-development/2;labels=%s%s%s",
        version, aq ? "adapter=aq-expression;lookback=1..1000;expr-depth<20;pre-node-count<92;numeric=+-1e15;extra=Std,Var,Sum,Max,Min" :
                      "adapter=gp-grid;lookback=1..1000;expr-depth=6;expr-nodes=63;value=(u16-400)/100;ATR,R=u16/4;risk=mgen-risk-domain/1",
        signal, signal, labels, version == 1 ? "" :
        ";orders=market;entry=long:ask,short:bid;exit=long:bid,short:ask;position=one-net;"
        "exact=compile+whole-rule;variation=compile+alter;component=typed-role+graft;"
        "reuse=same-labels+scoped-witness;witness=closed-trades+declared-development-measures",
        version<3 ? "" : ";expression=closed-ohlc,power:price1-constant0,binary:arity2,same-unit:Add-Sub-Greater-Less,"
        "Mul:add-powers,Div:subtract-powers,Var:double-power;component-constraints=typed-donor,typed-host,same-power,compile;"
        "variation-constraints=distinct-executable-key;reuse-constraints=masked-mature-development-only");
}
#endif
