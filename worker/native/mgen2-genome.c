#include "mgen2.h"
#include "mgen-final-client.h"
#ifdef MVGP
#include "mvgp-search-neighbors.h"
#endif

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

uint64_t gp_random(GpRandom *random)
{
    return mgen_seed_mix(random->state += UINT64_C(0x9e3779b97f4a7c15));
}

unsigned int gp_pick(GpRandom *random, unsigned int size)
{
    uint64_t value, threshold = (UINT64_C(0) - size) % size;
    do { value = gp_random(random); } while(value < threshold);
    return (unsigned int)(value % size);
}

static unsigned int arity(unsigned int op)
{
    if(op >= GP_ADD && op <= GP_MIN) return 2;
    return op >= GP_ABS ? 1 : 0;
}

static _Thread_local struct {
    GpRandom random;
    uint64_t point,seed;
    unsigned dim,role;
} grammar;

static unsigned grammar_pick(GpRandom *rng,unsigned choices)
{
    if(rng!=&grammar.random) return gp_pick(rng,choices);
    return (unsigned)(gp_design_coordinate(grammar.seed, grammar.point, grammar.dim++) * choices);
}

static void grammar_dim(GpRandom *rng,unsigned slot)
{
    if(rng==&grammar.random) grammar.dim=grammar.role+slot;
}

static unsigned int depth(size_t index)
{
    unsigned int level = 0;
    for(++index; index > 1; index >>= 1) level++;
    return level;
}

static void erase(GpNode tree[GP_TREE_SIZE], size_t index)
{
    if(index >= GP_TREE_SIZE || tree[index].op == GP_UNUSED) return;
    unsigned int children = arity(tree[index].op);
    tree[index] = (GpNode){0};
    for(unsigned int slot = 0; slot < children; slot++) erase(tree, 2 * index + 1 + slot);
}

typedef struct { uint16_t min, max; } GeneRange;
static const GeneRange expression_period = {2, 96};
static const GeneRange atr_stop_period = {2, 100};
static const GeneRange exit_multiple = {2, 40};
static const GeneRange rule_first[] = {
    [GP_FORMULA] = {3, 122}, [GP_EMA] = {2, 100}, [GP_RSI] = {2, 50},
    [GP_CHANNEL] = {2, 300}, [GP_TIMED] = {1, 200},
};
static const GeneRange rule_second[] = {
    [GP_FORMULA] = {0, 800}, [GP_EMA] = {3, 300}, [GP_RSI] = {15, 85},
};

static uint16_t draw_gene(GpRandom *random, GeneRange range)
{
    return (uint16_t)(range.min + grammar_pick(random, range.max - range.min + 1u));
}

static uint16_t draw_period(GpRandom *random, GeneRange range, unsigned int scale)
{
    if(scale < GP_SEARCH_SCALES) {
        const unsigned int width = range.max - range.min + 1u;
        const unsigned int start = scale * width / GP_SEARCH_SCALES;
        const unsigned int end = (scale + 1u) * width / GP_SEARCH_SCALES;
        range.max = (uint16_t)(range.min + end - 1u);
        range.min = (uint16_t)(range.min + start);
    }
    return draw_gene(random, range);
}

static GeneRange slow_ema_range(uint16_t fast)
{
    return (GeneRange){fast + 1u, rule_second[GP_EMA].max};
}

static uint16_t period(GpRandom *random)
{
    return draw_gene(random, expression_period);
}

static void grow_price(GpNode tree[GP_TREE_SIZE], size_t index, unsigned int levels, GpRandom *random,
                       unsigned int scale)
{
    static const uint16_t operators[] = {GP_LAG, GP_MEAN, GP_MIN, GP_MAX};
    grammar_dim(random,8+3*(unsigned)index);
    if(levels == 1 || grammar_pick(random, 4) == 0) {
        tree[index] = (GpNode){GP_PRICE, (uint16_t)grammar_pick(random, 4)};
        return;
    }
    uint16_t op = operators[grammar_pick(random, 4)];
    tree[index] = (GpNode){op, op == GP_LAG || op == GP_MEAN ? draw_period(random, expression_period, scale) : 0};
    for(unsigned int slot = 0; slot < arity(op); slot++)
        grow_price(tree, 2 * index + 1 + slot, levels - 1, random, scale);
}

static void normalized_change(GpNode tree[GP_TREE_SIZE], GpRandom *random, unsigned int scale)
{
    /* Delta(price) / Mean(Max(high, previous close) - Min(low, previous close)). */
    tree[0] = (GpNode){GP_DIV, 0};
    tree[1] = (GpNode){GP_DELTA, draw_period(random, expression_period, scale)};
    tree[3] = (GpNode){GP_PRICE, (uint16_t)grammar_pick(random, 4)};
    tree[2] = (GpNode){GP_MEAN, draw_period(random, expression_period, scale)};
    tree[5] = (GpNode){GP_SUB, 0};
    tree[11] = (GpNode){GP_MAX, 0};
    tree[12] = (GpNode){GP_MIN, 0};
    tree[23] = (GpNode){GP_PRICE, 1};
    tree[25] = (GpNode){GP_PRICE, 2};
    tree[24] = tree[26] = (GpNode){GP_LAG, 1};
    tree[49] = tree[53] = (GpNode){GP_PRICE, 3};
}

enum Dimension { INVALID, PRICE_LEVEL, PRICE_CHANGE, RATIO, CONSTANT };

static enum Dimension dimension(const GpNode tree[GP_TREE_SIZE], size_t index)
{
    if(index >= GP_TREE_SIZE) return INVALID;
    uint16_t op = tree[index].op;
    if(op == GP_PRICE) return PRICE_LEVEL;
    if(op == GP_VALUE) return CONSTANT;
    if(!arity(op)) return INVALID;
    enum Dimension a = dimension(tree, 2 * index + 1);
    if(a == INVALID) return INVALID;
    if(op == GP_ABS || op == GP_LAG || op == GP_MEAN) return a;
    if(op == GP_DELTA) return a == PRICE_LEVEL ? PRICE_CHANGE : a;
    enum Dimension b = dimension(tree, 2 * index + 2);
    if(b == INVALID) return INVALID;
    if(a == PRICE_LEVEL && b == PRICE_LEVEL) {
        if(op == GP_SUB) return PRICE_CHANGE;
        if(op == GP_ADD) return INVALID;
    }
    if((op == GP_ADD || op == GP_SUB) && a == PRICE_LEVEL && b == PRICE_CHANGE) return PRICE_LEVEL;
    if(op == GP_ADD && a == PRICE_CHANGE && b == PRICE_LEVEL) return PRICE_LEVEL;
    bool scalar_a = a == CONSTANT || a == RATIO, scalar_b = b == CONSTANT || b == RATIO;
    if(op == GP_MUL || op == GP_DIV) {
        if(op == GP_DIV && a == b && (a == PRICE_CHANGE || a == PRICE_LEVEL)) return RATIO;
        if(scalar_a && scalar_b) return a == CONSTANT && b == CONSTANT ? CONSTANT : RATIO;
        if(scalar_b) return a;
        return op == GP_MUL && scalar_a ? b : INVALID;
    }
    if(scalar_a && scalar_b && a != b) return RATIO;
    return a == b ? a : INVALID;
}

static bool comparable(const GpRule *rule)
{
    if(rule->kind != GP_FORMULA) return true;
    enum Dimension unit = dimension(rule->tree, 0);
    return rule->mode ? unit != INVALID && unit != CONSTANT : unit == RATIO;
}

static void generate_formula(GpRule *rule, uint16_t mode, GpRandom *random, unsigned int scale)
{
    *rule = (GpRule){ .kind = GP_FORMULA, .mode = mode };
    rule->reverse = (uint16_t)grammar_pick(random, 2);
    if(rule->mode == 0) {
        rule->second = draw_gene(random, rule_second[GP_FORMULA]);
        normalized_change(rule->tree, random, scale);
    } else {
        rule->first = draw_period(random, rule_first[GP_FORMULA], scale);
        grow_price(rule->tree, 0, 2 + grammar_pick(random, 2), random, scale);
    }
}

static void formula_random(GpRule *rule, GpRandom *random)
{
    generate_formula(rule, (uint16_t)gp_pick(random, 3), random, GP_SEARCH_SCALES);
}

static void generate_rule(GpRule *rule, bool entry, GpRandom *random, unsigned int branch, unsigned int scale)
{
    *rule = (GpRule){ .kind = branch < 3 ? GP_FORMULA : (uint16_t)(branch - 2) };
    switch(rule->kind) {
        case GP_FORMULA:
            generate_formula(rule, (uint16_t)branch, random, scale);
            break;
        case GP_EMA:
            rule->first = draw_period(random, rule_first[GP_EMA], scale);
            rule->second = draw_period(random, slow_ema_range(rule->first), scale);
            break;
        case GP_RSI:
            rule->first = draw_period(random, rule_first[GP_RSI], scale);
            rule->second = draw_gene(random, rule_second[GP_RSI]);
            rule->mode = entry ? (uint16_t)grammar_pick(random, 2) : 0;
            break;
        case GP_CHANNEL:
        case GP_TIMED: rule->first = draw_period(random, rule_first[rule->kind], scale); break;
    }
}

static unsigned int rule_branch(const GpRule *rule)
{
    return rule->kind == GP_FORMULA ? rule->mode : rule->kind + 2u;
}

unsigned int gp_genome_branch(const GpGenome *genome)
{
    return rule_branch(&genome->entry) * GP_EXIT_BRANCHES + rule_branch(&genome->exit);
}

static void rule_random(GpRule *rule, bool entry, GpRandom *random)
{
    if(random==&grammar.random) {grammar.role=entry?0:32;grammar.dim=grammar.role;}
    const unsigned int kind = grammar_pick(random, entry ? GP_TIMED : GP_TIMED + 1);
    const unsigned int branch = kind == GP_FORMULA ? grammar_pick(random, 3) : kind + 2;
    grammar_dim(random,2);
    generate_rule(rule, entry, random, branch, GP_SEARCH_SCALES);
}

static void draw_parameters(GpRiskDomain domain, GpGenome *genome, GpRandom *random, unsigned int scale)
{
    if(random==&grammar.random) {grammar.role=64;grammar.dim=64;}
    genome->direction = (uint16_t)grammar_pick(random, 3);
    genome->filter = grammar_pick(random, 3) ? 0 : draw_period(random, (GeneRange){2, 300}, scale);
    grammar_dim(random,3);
    if(grammar_pick(random, 2)) {
        genome->stop_period = draw_period(random, atr_stop_period, scale);
        genome->stop_multiple = draw_gene(random, exit_multiple);
        genome->target = grammar_pick(random, 4) ? 0 : draw_gene(random, exit_multiple);
        grammar_dim(random,8);
        unsigned magnitude=1u << grammar_pick(random,gp_risk_bucket_count(domain));
        unsigned available=(unsigned)domain.max_bp-domain.min_bp+2u-magnitude;
        genome->risk_bp=(uint16_t)(domain.min_bp-1u+magnitude+grammar_pick(random,magnitude<available?magnitude:available));
    }
}

void gp_generate(GpRiskDomain domain, GpGenome *genome, GpRandom *random)
{
    *genome = (GpGenome){0};
    rule_random(&genome->entry, true, random);
    rule_random(&genome->exit, false, random);
    draw_parameters(domain, genome, random, GP_SEARCH_SCALES);
}

void gp_generate_design(GpRiskDomain domain, GpGenome *genome,GpStudyGenerator mode,uint64_t seed,uint64_t point)
{
    if(mode==GP_GENERATOR_HALTON) {
        grammar.seed=seed;
        grammar.point=point;
        gp_generate(domain, genome,&grammar.random);
    } else {
        GpRandom independent={.state=mgen_seed_mix(seed^mgen_seed_mix(point))};
        gp_generate(domain, genome,&independent);
    }
}

void gp_generate_branch_scales(GpRiskDomain domain, GpGenome *genome, GpRandom *random, unsigned int branch,
                               unsigned int entry_scale, unsigned int exit_scale)
{
    *genome = (GpGenome){0};
    generate_rule(&genome->entry, true, random, branch / GP_EXIT_BRANCHES, entry_scale);
    generate_rule(&genome->exit, false, random, branch % GP_EXIT_BRANCHES, exit_scale);
    draw_parameters(domain, genome, random, entry_scale);
}

void gp_generate_branch(GpRiskDomain domain, GpGenome *genome, GpRandom *random, unsigned int branch, unsigned int scale)
{
    gp_generate_branch_scales(domain, genome, random, branch, scale, scale);
}

static bool legacy_hint_range(const json_object *rule, const char *name, GeneRange *range)
{
    json_object *band;
    if(!json_object_object_get_ex(rule, name, &band)) return true;
    if(!json_object_is_type(band, json_type_array) || json_object_array_length(band) != 2) return false;
    json_object *low = json_object_array_get_idx(band, 0), *high = json_object_array_get_idx(band, 1);
    if(!json_object_is_type(low, json_type_int) || !json_object_is_type(high, json_type_int)) return false;
    const int64_t left = json_object_get_int64(low), right = json_object_get_int64(high);
    if(left > right || left > range->max || right < range->min) return false;
    if(left > range->min) range->min = (uint16_t)left;
    if(right < range->max) range->max = (uint16_t)right;
    return true;
}

static bool legacy_hint_rule(GpRule *rule, const json_object *hint, bool entry, GpRandom *random)
{
    json_object *label = json_object_object_get(hint, "kind");
    if(!json_object_is_type(label, json_type_string)) return false;
    const char *kind = json_object_get_string(label);
    if(strcmp(kind, "formula") == 0) {
        formula_random(rule, random);
        return true;
    }
    if(strcmp(kind, "ema_cross") == 0) {
        GeneRange fast = rule_first[GP_EMA], slow = rule_second[GP_EMA];
        if(!legacy_hint_range(hint, "fast", &fast) || !legacy_hint_range(hint, "slow", &slow) || fast.min >= slow.max)
            return false;
        if(fast.max >= slow.max) fast.max = slow.max - 1;
        *rule = (GpRule){.kind = GP_EMA, .first = draw_gene(random, fast)};
        if(slow.min <= rule->first) slow.min = rule->first + 1;
        rule->second = draw_gene(random, slow);
        return true;
    }
    uint16_t op, mode = 0;
    if(strcmp(kind, "rsi_cross") == 0 || (entry && strcmp(kind, "rsi_state") == 0)) {
        op = GP_RSI;
        mode = strcmp(kind, "rsi_state") == 0;
    } else if(strcmp(kind, entry ? "channel_breakout" : "channel_midpoint") == 0) op = GP_CHANNEL;
    else if(!entry && strcmp(kind, "time") == 0) op = GP_TIMED;
    else return false;
    GeneRange length = rule_first[op];
    if(!legacy_hint_range(hint, op == GP_TIMED ? "bars" : "period", &length)) return false;
    *rule = (GpRule){.kind = op, .first = draw_gene(random, length), .mode = mode};
    if(op == GP_RSI) rule->second = draw_gene(random, rule_second[GP_RSI]);
    return true;
}

bool gp_generate_legacy_hint(GpRiskDomain domain, GpGenome *genome, GpRandom *random, const json_object *hint)
{
    json_object *direction = json_object_object_get(hint, "direction");
    if(!json_object_is_type(direction, json_type_string)) return false;
    const char *side = json_object_get_string(direction);
    uint16_t value;
    if(strcmp(side, "long") == 0) value = 0;
    else if(strcmp(side, "short") == 0) value = 1;
    else if(strcmp(side, "both") == 0) value = 2;
    else return false;
    GpGenome candidate = {0};
    if(!legacy_hint_rule(&candidate.entry, json_object_object_get(hint, "entry"), true, random) ||
       !legacy_hint_rule(&candidate.exit, json_object_object_get(hint, "exit"), false, random)) return false;
    draw_parameters(domain, &candidate, random, GP_SEARCH_SCALES);
    candidate.direction = value;
    *genome = candidate;
    return true;
}

static const char *hint_text(const json_object *object, const char *name)
{
    json_object *field = json_object_object_get(object, name);
    return json_object_is_type(field, json_type_string) ? json_object_get_string(field) : "";
}

static bool hint_number(json_object *value, double *number)
{
    if(!json_object_is_type(value, json_type_int) && !json_object_is_type(value, json_type_double)) return false;
    *number = json_object_get_double(value);
    return isfinite(*number);
}

static bool hint_uint(json_object *value, unsigned min, unsigned max, uint16_t *out)
{
    if(!json_object_is_type(value, json_type_int)) return false;
    int64_t n = json_object_get_int64(value);
    if(n < min || n > max) return false;
    *out = (uint16_t)n;
    return true;
}

static bool hint_grid(json_object *value, int scale, int bias, uint16_t *out)
{
    double n;
    if(!hint_number(value, &n) || n < -bias / (double)scale || n > (UINT16_MAX - bias) / (double)scale) return false;
    long code = lround(n * scale) + bias;
    if(code < 0 || code > UINT16_MAX || (code - bias) / (double)scale != n) return false;
    *out = (uint16_t)code;
    return true;
}

static const char *const hint_prices[] = {"open", "high", "low", "close"};
static const char *const hint_ops[] = {"Add", "Sub", "Mul", "Div", "Greater", "Less", "Abs", "Ref", "Delta", "Mean"};
static const char *const hint_refs[] = {"threshold", "mean", "cross"};

static bool hint_expression(GpNode *tree, size_t i, json_object *node)
{
    if(i >= GP_TREE_SIZE || !json_object_is_type(node, json_type_object)) return false;
    const char *feature = hint_text(node,"feature");
    for(unsigned n=0; n<4; n++) if(!strcmp(feature,hint_prices[n])) {
        tree[i]=(GpNode){GP_PRICE,n};
        return true;
    }
    json_object *value=json_object_object_get(node,"value");
    if(value) {
        tree[i].op=GP_VALUE;
        return hint_grid(value,100,400,&tree[i].operand);
    }
    const char *op=hint_text(node,"op");
    json_object *args=json_object_object_get(node,"args");
    if(!json_object_is_type(args,json_type_array)) return false;
    for(unsigned kind=GP_ADD; kind<=GP_MEAN; kind++) if(!strcmp(op,hint_ops[kind-GP_ADD])) {
        const unsigned count=arity(kind), window=kind>=GP_LAG;
        if(json_object_array_length(args)!=count+window) return false;
        tree[i].op=kind;
        if(window && !hint_uint(json_object_array_get_idx(args,count),1,1000,&tree[i].operand)) return false;
        for(unsigned child=0;child<count; child++)
            if(!hint_expression(tree,2*i+1+child,json_object_array_get_idx(args,child))) return false;
        return true;
    }
    return false;
}

bool gp_hint_subtree_supported(json_object *node)
{
    GpNode tree[GP_TREE_SIZE]={0};
    return hint_expression(tree,0,node);
}

static bool hint_rule(GpRule *rule, json_object *desc, bool entry)
{
    const char *kind=hint_text(desc,"kind");
    *rule=(GpRule){0};
    if(!strcmp(kind,"formula")) {
        json_object *signal=json_object_object_get(desc,"signal");
        const char *reference=hint_text(desc,"reference");
        double weight;
        if(!hint_number(json_object_object_get(signal,"weight"),&weight) || fabs(weight)!=1 ||
           !hint_expression(rule->tree,0,json_object_object_get(signal,"expression"))) return false;
        rule->reverse=weight<0;
        for(unsigned n=0;n<3;n++) if(!strcmp(reference,hint_refs[n])) {
            rule->mode=n;
            if(!n) return hint_grid(json_object_object_get(signal,"threshold"),100,400,&rule->second);
            return hint_uint(json_object_object_get(desc,"period"),2,1000,&rule->first);
        }
        return false;
    }
    if(!strcmp(kind,"ema_cross")) {
        rule->kind=GP_EMA;
        return hint_uint(json_object_object_get(desc,"fast"),2,999,&rule->first) &&
               hint_uint(json_object_object_get(desc,"slow"),rule->first+1,1000,&rule->second);
    }
    if(!strcmp(kind,"rsi_cross") || (entry && !strcmp(kind,"rsi_state"))) {
        rule->kind=GP_RSI;
        rule->mode=!strcmp(kind,"rsi_state");
        return hint_uint(json_object_object_get(desc,"period"),2,1000,&rule->first) &&
               hint_uint(json_object_object_get(desc,"level"),0,100,&rule->second);
    }
    if(!strcmp(kind,entry ? "channel_breakout" : "channel_midpoint")) {
        rule->kind=GP_CHANNEL;
        return hint_uint(json_object_object_get(desc,"period"),2,1000,&rule->first);
    }
    rule->kind=GP_TIMED;
    return !entry && !strcmp(kind,"time") && hint_uint(json_object_object_get(desc,"bars"),1,UINT16_MAX,&rule->first);
}

bool gp_hint_descriptor(GpGenome *out, const json_object *desc)
{
    GpGenome g={0};
    const char *side=hint_text(desc,"direction");
    if(!strcmp(side,"short")) g.direction=1;
    else if(!strcmp(side,"both")) g.direction=2;
    else if(strcmp(side,"long")) return false;
    if(!hint_rule(&g.entry,json_object_object_get(desc,"entry"),true) ||
       !hint_rule(&g.exit,json_object_object_get(desc,"exit"),false)) return false;
    json_object *filter=json_object_object_get(desc,"filter"), *stop=json_object_object_get(desc,"stop");
    json_object *target=json_object_object_get(desc,"target"), *risk=json_object_object_get(desc,"risk_bp");
    if(filter && (strcmp(hint_text(filter,"kind"),"trend") ||
                  !hint_uint(json_object_object_get(filter,"period"),2,1000,&g.filter))) return false;
    if(stop) {
        if(!hint_uint(json_object_object_get(stop,"period"),2,1000,&g.stop_period) ||
           !hint_grid(json_object_object_get(stop,"multiple"),4,0,&g.stop_multiple) || !g.stop_multiple ||
           !hint_uint(risk,1,UINT16_MAX,&g.risk_bp)) return false;
        if(target && (!hint_grid(json_object_object_get(target,"multiple"),4,0,&g.target) || !g.target)) return false;
    } else if(target || risk) return false;
    *out=g;
    return true;
}

bool gp_hint_component(GpGenome *local, const json_object *desc, bool entry)
{
    GpRule imported;
    if(!hint_rule(&imported,json_object_object_get(desc,entry ? "entry" : "exit"),entry)) return false;
    GpRule *slot=entry ? &local->entry : &local->exit;
    if(!memcmp(&imported,slot,sizeof imported)) return false;
    *slot=imported;
    return true;
}
static size_t pick_node(const GpNode tree[GP_TREE_SIZE], GpRandom *random)
{
    size_t nodes[GP_TREE_SIZE], count = 0;
    for(size_t i = 0; i < GP_TREE_SIZE; i++) {
        if(tree[i].op != GP_UNUSED) nodes[count++] = i;
    }
    return nodes[gp_pick(random, (unsigned int)count)];
}

static bool subtree_fits(const GpNode tree[GP_TREE_SIZE], size_t index, unsigned int remaining)
{
    if(!remaining) return false;
    for(unsigned int slot = 0; slot < arity(tree[index].op); slot++) {
        if(!subtree_fits(tree, 2 * index + 1 + slot, remaining - 1)) return false;
    }
    return true;
}

static void copy_subtree(GpNode destination[GP_TREE_SIZE], size_t to,
                         const GpNode source[GP_TREE_SIZE], size_t from)
{
    destination[to] = source[from];
    for(unsigned int slot = 0; slot < arity(source[from].op); slot++)
        copy_subtree(destination, 2 * to + 1 + slot, source, 2 * from + 1 + slot);
}

static void rule_crossover(GpRule *destination, const GpRule *source, GpRandom *random)
{
    if(destination->kind != GP_FORMULA || source->kind != GP_FORMULA
        || !destination->mode || !source->mode || gp_pick(random, 3) == 0) {
        *destination = *source;
        return;
    }
    size_t from = pick_node(source->tree, random), to = pick_node(destination->tree, random);
    if(dimension(source->tree, from) == dimension(destination->tree, to)
        && subtree_fits(source->tree, from, GP_DEPTH - depth(to))) {
        erase(destination->tree, to);
        copy_subtree(destination->tree, to, source->tree, from);
    }
}

void gp_crossover(GpGenome *child, const GpGenome *left, const GpGenome *right, GpRandom *random)
{
    *child = *left;
    switch(gp_pick(random, 6)) {
        case 0: rule_crossover(&child->entry, &right->entry, random); break;
        case 1: rule_crossover(&child->exit, &right->exit, random); break;
        case 2: child->direction = right->direction; break;
        case 3: child->filter = right->filter; break;
        case 4:
            child->stop_period = right->stop_period;
            child->stop_multiple = right->stop_multiple;
            child->target = right->target;
            child->risk_bp = right->risk_bp;
            break;
        case 5:
            if(child->stop_multiple && right->stop_multiple) {
                child->target = right->target;
                child->risk_bp = right->risk_bp;
            }
            break;
    }
    if(!comparable(&child->entry)) formula_random(&child->entry, random);
    if(!comparable(&child->exit)) formula_random(&child->exit, random);
}

static void rule_mutate(GpRule *rule, bool entry, GpRandom *random)
{
    if(rule->kind == GP_FORMULA && gp_pick(random, 4)) {
        if(!rule->mode && rule->tree[0].op == GP_DIV && rule->tree[1].op == GP_DELTA
            && rule->tree[2].op == GP_MEAN && rule->tree[3].op == GP_PRICE) {
            switch(gp_pick(random, 5)) {
                case 0: rule->tree[1].operand = period(random); break;
                case 1: rule->tree[2].operand = period(random); break;
                case 2: rule->tree[3].operand = (uint16_t)gp_pick(random, 4); break;
                case 3: rule->second = draw_gene(random, rule_second[GP_FORMULA]); break;
                case 4: rule->reverse ^= 1; break;
            }
            return;
        }
        size_t index = pick_node(rule->tree, random);
        if(dimension(rule->tree, index) == PRICE_LEVEL) {
            erase(rule->tree, index);
            unsigned int levels = GP_DEPTH - depth(index);
            grow_price(rule->tree, index, 1 + gp_pick(random, levels < 3 ? levels : 3), random, GP_SEARCH_SCALES);
        } else {
            formula_random(rule, random);
        }
    } else {
        rule_random(rule, entry, random);
    }
}

void gp_mutate(GpRiskDomain domain, GpGenome *genome, GpRandom *random)
{
    GpGenome fresh;
    gp_generate(domain, &fresh, random);
    switch(gp_pick(random, 8)) {
        case 0: rule_mutate(&genome->entry, true, random); break;
        case 1: rule_mutate(&genome->exit, false, random); break;
        case 2: genome->direction = fresh.direction; break;
        case 3: genome->filter = fresh.filter; break;
        case 4:
            genome->stop_period = fresh.stop_period;
            genome->stop_multiple = fresh.stop_multiple;
            genome->target = fresh.target;
            genome->risk_bp = fresh.risk_bp;
            break;
        case 5:
            if(genome->stop_multiple && fresh.stop_multiple) genome->stop_multiple = fresh.stop_multiple;
            break;
        case 6: if(genome->stop_multiple) genome->target = fresh.target; break;
        case 7: if(genome->stop_multiple && fresh.risk_bp) genome->risk_bp = fresh.risk_bp; break;
    }
    if(!comparable(&genome->entry)) formula_random(&genome->entry, random);
    if(!comparable(&genome->exit)) formula_random(&genome->exit, random);
}

void gp_mutate_signal(GpRule *rule, bool entry, GpRandom *random)
{
    rule_mutate(rule, entry, random);
    if(!comparable(rule)) formula_random(rule, random);
}

typedef struct { const uint16_t *gene; uint16_t value; } NeighborStep;

static size_t gene_steps(NeighborStep *steps, const uint16_t *gene, GeneRange range, unsigned int scale)
{
    if(*gene < range.min || *gene > range.max) return 0;
    const unsigned int span = range.max - range.min;
    unsigned int distance = 1;
    if(scale == 1) distance = (span + 31) / 32;
    if(scale == 2) distance = (span + 7) / 8;
    size_t count = 0;
    if(*gene > range.min) {
        unsigned int value = *gene > range.min + distance ? *gene - distance : range.min;
        steps[count++] = (NeighborStep){gene, (uint16_t)value};
    }
    if(*gene < range.max) {
        unsigned int value = *gene + distance < range.max ? *gene + distance : range.max;
        steps[count++] = (NeighborStep){gene, (uint16_t)value};
    }
    return count;
}

static size_t expression_period_steps(NeighborStep *steps, const GpRule *rule, unsigned int scale)
{
    size_t count = 0;
    for(size_t i = 0; i < GP_TREE_SIZE; i++) {
        const GpNode *node = &rule->tree[i];
        if(node->op == GP_LAG || node->op == GP_MEAN || node->op == GP_DELTA)
            count += gene_steps(steps + count, &node->operand, expression_period, scale);
    }
    return count;
}

static size_t rule_steps(NeighborStep *steps, const GpRule *rule, unsigned int scale)
{
    size_t count = 0;
    GeneRange first = rule_first[rule->kind];
    if(rule->kind == GP_EMA && rule->second <= first.max) first.max = rule->second - 1u;
    if(rule->kind != GP_FORMULA || rule->mode) count += gene_steps(steps, &rule->first, first, scale);
    if(rule->kind == GP_EMA || rule->kind == GP_RSI || (rule->kind == GP_FORMULA && !rule->mode)) {
        GeneRange second = rule->kind == GP_EMA ? slow_ema_range(rule->first) : rule_second[rule->kind];
        count += gene_steps(steps + count, &rule->second, second, scale);
    }
    if(rule->kind == GP_FORMULA) count += expression_period_steps(steps + count, rule, scale);
    return count;
}

static size_t neighbor_field(const void *base, const uint16_t *gene)
{
    return (size_t)((const unsigned char *)gene - (const unsigned char *)base);
}

static void apply_neighbor(void *base, NeighborStep step)
{
    memcpy((unsigned char *)base + neighbor_field(base, step.gene), &step.value, sizeof(step.value));
}

#ifdef MGEN4_CPU
void gp_scaled_exit_neighbor(GpRule *exit_rule, uint64_t step, unsigned int scale)
{
    NeighborStep steps[2 * (GP_TREE_SIZE + 2)];
    const size_t count = rule_steps(steps, exit_rule, scale);
    if(count) apply_neighbor(exit_rule, steps[step % count]);
}
#endif

static size_t genome_steps(NeighborStep *steps, GpRiskDomain domain, const GpGenome *genome, unsigned int scale)
{
    size_t count = rule_steps(steps, &genome->entry, scale);
    count += rule_steps(steps + count, &genome->exit, scale);
    if(genome->stop_multiple) {
        count += gene_steps(steps + count, &genome->risk_bp, (GeneRange){domain.min_bp, domain.max_bp}, scale);
        if(scale) for(unsigned side=0;side<2;side++) {
            uint16_t probe=gp_exposure_probe(domain,genome->risk_bp,side!=0);
            if(!probe) continue;
            bool known=false;
            for(size_t i=0;i<count;i++) if(steps[i].gene==&genome->risk_bp && steps[i].value==probe) known=true;
            if(!known) steps[count++]=(NeighborStep){.gene=&genome->risk_bp,.value=probe};
        }
    }
    return count;
}

void gp_scaled_neighbor(GpRiskDomain domain, GpGenome *genome, uint64_t step, unsigned int scale)
{
    NeighborStep steps[4 * (GP_TREE_SIZE + 2) + 4];
    const size_t count = genome_steps(steps, domain, genome, scale);
    if(count) apply_neighbor(genome, steps[step % count]);
}

#ifdef MVGP
static GpNeighbor encode_neighbor(const GpGenome *genome, NeighborStep step)
{
    return (GpNeighbor){neighbor_field(genome, step.gene), *step.gene, step.value};
}

static size_t encode_neighbor_choices(const GpGenome *genome, const NeighborStep *steps, size_t count,
                                      uint64_t step, GpNeighbor *choices, size_t capacity)
{
    if(!count) return 0;
    size_t used = 0;
    const size_t first = step % count;
    for(size_t i = 0; i < count && used < capacity; i++) {
        const GpNeighbor choice = encode_neighbor(genome, steps[(first + i) % count]);
        size_t j = 0;
        while(j < used && (choices[j].field != choice.field || choices[j].after != choice.after)) j++;
        if(j == used) choices[used++] = choice;
    }
    return used;
}

size_t gp_neighbor_choices(GpRiskDomain domain, const GpGenome *genome, uint64_t step, unsigned int scale,
                           GpNeighbor *choices, size_t capacity)
{
    NeighborStep steps[4 * (GP_TREE_SIZE + 2) + 4];
    const size_t count = genome_steps(steps, domain, genome, scale);
    return encode_neighbor_choices(genome, steps, count, step, choices, capacity);
}

size_t gp_robust_neighbor_choices(const GpGenome *genome, uint64_t step, unsigned int scale,
                                  bool adjust_entry, GpNeighbor *choices, size_t capacity)
{
    NeighborStep steps[2 * (GP_TREE_SIZE + 2) + 7];
    size_t count = rule_steps(steps, adjust_entry ? &genome->entry : &genome->exit, scale);
    if(!adjust_entry && genome->stop_multiple) {
        count += gene_steps(steps + count, &genome->stop_period, atr_stop_period, scale);
        count += gene_steps(steps + count, &genome->stop_multiple, exit_multiple, scale);
        count += gene_steps(steps + count, &genome->target, exit_multiple, scale);
        steps[count++] = (NeighborStep){&genome->target, genome->target ? 0 : exit_multiple.min};
    }
    return encode_neighbor_choices(genome, steps, count, step, choices, capacity);
}

size_t gp_robust_protection_choices(const GpGenome *genome, uint64_t step,
                                    GpProtectionNeighbor *choices, size_t capacity)
{
    if(!genome->stop_multiple || !genome->target) return 0;
    const unsigned int distance = (unsigned int)genome->stop_multiple * genome->target;
    const unsigned int span = exit_multiple.max - exit_multiple.min + 1u;
    const unsigned int first = (unsigned int)(step % span);
    size_t used = 0;
    for(unsigned int i = 0; i < span && used < capacity; i++) {
        const unsigned int stop = exit_multiple.min + (first + i) % span;
        if(stop == genome->stop_multiple) continue;
        const unsigned int target = (distance + stop / 2u) / stop;
        if(target < exit_multiple.min || target > exit_multiple.max || target == genome->target) continue;
        choices[used++] = (GpProtectionNeighbor){(uint16_t)stop, (uint16_t)target};
    }
    return used;
}

static size_t exit_repair_period_steps(NeighborStep *steps, const GpGenome *genome, unsigned int scale)
{
    const GpRule *rule = &genome->exit;
    size_t count = rule->kind == GP_FORMULA ? expression_period_steps(steps, rule, scale) : 0;
    if(rule->kind == GP_CHANNEL || rule->mode)
        count += gene_steps(steps + count, &rule->first, rule_first[rule->kind], scale);
    if(genome->stop_multiple)
        count += gene_steps(steps + count, &genome->stop_period, atr_stop_period, scale);
    return count;
}

size_t gp_robust_exit_period_pairs(const GpGenome *genome, uint64_t step, unsigned int scale,
                                  GpExitPeriodPair *choices, size_t capacity)
{
    if(!gp_exit_period_pairs_supported(&genome->exit)) return 0;
    NeighborStep primary_steps[2 * (GP_TREE_SIZE + 2)], fine_steps[2 * (GP_TREE_SIZE + 2)];
    const size_t primary_count = exit_repair_period_steps(primary_steps, genome, scale);
    const size_t fine_count = exit_repair_period_steps(fine_steps, genome, 0);
    const size_t pairs = primary_count * fine_count;
    if(!pairs) return 0;
    const size_t first = step % pairs;
    size_t used = 0;
    for(size_t i = 0; i < pairs && used < capacity; i++) {
        const size_t pair = (first + i) % pairs;
        const GpNeighbor primary = encode_neighbor(genome, primary_steps[pair / fine_count]);
        const GpNeighbor fine = encode_neighbor(genome, fine_steps[pair % fine_count]);
        if(primary.field == fine.field || (!scale && primary.field > fine.field)) continue;
        choices[used++] = (GpExitPeriodPair){primary, fine};
    }
    return used;
}

void gp_apply_neighbor(GpGenome *genome, GpNeighbor choice)
{
    if(choice.field <= sizeof(*genome) - sizeof(choice.after))
        memcpy((unsigned char *)genome + choice.field, &choice.after, sizeof(choice.after));
}
#endif

enum {
    OP_PRICE = 0, OP_CONSTANT = 1, OP_SMA = 3, OP_EMA = 4, OP_RSI = 7, OP_ATR = 11,
    OP_HIGHEST = 14, OP_LOWEST = 15, OP_LAG = 16, OP_ABS = 19, OP_MIN = 20, OP_MAX = 21,
    OP_ADD = 22, OP_SUB = 23, OP_MUL = 24, OP_DIV = 25, OP_COMPARE = 29, OP_CROSS = 30,
    OP_AND = 31, OP_CONTEXT = 47
};
enum { NATIVE_MAX_NODES = 129, NATIVE_NODE_BYTES = 32, NATIVE_PLAN_BYTES = 36 + NATIVE_MAX_NODES * NATIVE_NODE_BYTES + 96 };

typedef struct {
    unsigned int nodes, logical_nodes, long_nodes, used;
    unsigned int offsets[NATIVE_MAX_NODES], warmup[NATIVE_MAX_NODES];
    unsigned char bytes[NATIVE_PLAN_BYTES + NATIVE_NODE_BYTES];
    bool invalid;
} PlanBuffer;

static void unsigned_bytes(PlanBuffer *buffer, uint64_t value, unsigned int count)
{
    for(unsigned int i = 0; i < count; i++) buffer->bytes[buffer->used++] = (unsigned char)(value >> (8 * i));
}

static void bytes32(PlanBuffer *buffer, uint32_t value) { unsigned_bytes(buffer, value, 4); }

static void bytes64(PlanBuffer *buffer, double value)
{
    uint64_t raw;
    memcpy(&raw, &value, sizeof(raw));
    unsigned_bytes(buffer, raw, 8);
}

static unsigned int instruction(PlanBuffer *buffer, unsigned int opcode, unsigned int option, double number,
                                unsigned int inputs, unsigned int first, unsigned int second, unsigned int extra)
{
    const unsigned int logical = buffer->logical_nodes++;
    if(buffer->invalid) return 0;
    unsigned int warmup = 0;
    if(inputs > 0) warmup = buffer->warmup[first];
    if(inputs == 2 && buffer->warmup[second] > warmup) warmup = buffer->warmup[second];
    warmup += extra;
    const unsigned int offset = buffer->used;
    bytes32(buffer, opcode);
    bytes32(buffer, option);
    bytes64(buffer, number);
    bytes32(buffer, inputs);
    bytes32(buffer, 0);
    if(inputs > 0) bytes32(buffer, first);
    if(inputs == 2) bytes32(buffer, second);
    if(buffer->long_nodes) {
        const unsigned int peer = logical - buffer->long_nodes;
        if(peer < buffer->long_nodes && buffer->warmup[peer] == warmup &&
           memcmp(buffer->bytes + buffer->offsets[peer], buffer->bytes + offset, buffer->used - offset) == 0) {
            buffer->used = offset;
            return peer;
        }
    }
    if(buffer->nodes == NATIVE_MAX_NODES) {
        buffer->used = offset;
        buffer->invalid = true;
        return 0;
    }
    const unsigned int index = buffer->nodes++;
    buffer->warmup[index] = warmup;
    buffer->offsets[index] = offset;
    return index;
}

static unsigned int input(PlanBuffer *b, unsigned int op, unsigned int option, double value, unsigned int warmup)
{
    return instruction(b, op, option, value, 0, 0, 0, warmup);
}

static unsigned int unary(PlanBuffer *b, unsigned int op, unsigned int value, unsigned int source, unsigned int warmup)
{
    return instruction(b, op, 0, value, 1, source, 0, warmup);
}

static unsigned int pair(PlanBuffer *b, unsigned int op, unsigned int option, unsigned int a, unsigned int c)
{
    return instruction(b, op, option, 0, 2, a, c, op == OP_CROSS ? 1 : 0);
}

static double literal(unsigned int operand) { return ((int)operand - 400) / 100.0; }

static unsigned int expression(PlanBuffer *buffer, const GpNode *tree, size_t index)
{
    static const unsigned int binary[] = {OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MAX, OP_MIN};
    const GpNode node = tree[index];
    if(node.op == GP_PRICE) {
        unsigned int a = input(buffer, OP_PRICE, node.operand, 1, 1);
        unsigned int b = input(buffer, OP_CONSTANT, 0, 1, 0);
        return pair(buffer, OP_DIV, 0, a, b);
    }
    if(node.op == GP_VALUE) return input(buffer, OP_CONSTANT, 0, literal(node.operand), 0);
    unsigned int a = expression(buffer, tree, index * 2 + 1);
    if(node.op == GP_ABS) return unary(buffer, OP_ABS, 0, a, 0);
    if(node.op == GP_MEAN) return unary(buffer, OP_SMA, node.operand, a, node.operand);
    if(node.op == GP_LAG || node.op == GP_DELTA) {
        unsigned int lag = unary(buffer, OP_LAG, node.operand, a, node.operand);
        return node.op == GP_LAG ? lag : pair(buffer, OP_SUB, 0, a, lag);
    }
    unsigned int b = expression(buffer, tree, index * 2 + 2);
    return pair(buffer, binary[node.op - GP_ADD], 0, a, b);
}

static unsigned int condition(PlanBuffer *buffer, const GpRule *rule, bool entry, bool is_long)
{
    bool above = is_long == entry;
    bool cross = true;
    unsigned int a, b;
    switch(rule->kind) {
        case GP_FORMULA:
            a = expression(buffer, rule->tree, 0);
            if(rule->mode == 0) b = input(buffer, OP_CONSTANT, 0, literal(rule->second), 0);
            else {
                unsigned int previous = unary(buffer, OP_LAG, 1, a, 1);
                b = unary(buffer, OP_SMA, rule->first, previous, rule->first);
            }
            cross = rule->mode == 2;
            above = above != (rule->reverse != 0);
            break;
        case GP_EMA: {
            unsigned int close = input(buffer, OP_PRICE, 3, 1, 1);
            a = unary(buffer, OP_EMA, rule->first, close, 2 * rule->first);
            b = unary(buffer, OP_EMA, rule->second, close, 2 * rule->second);
            break;
        }
        case GP_RSI: {
            unsigned int close = input(buffer, OP_PRICE, 3, 1, 1);
            a = unary(buffer, OP_RSI, rule->first, close, 2 * rule->first);
            b = input(buffer, OP_CONSTANT, 0, is_long ? rule->second : 100 - rule->second, 0);
            cross = rule->mode == 0;
            break;
        }
        case GP_CHANNEL: {
            a = input(buffer, OP_PRICE, 3, 1, 1);
            unsigned int high = input(buffer, OP_PRICE, 1, 2, 2);
            unsigned int low = input(buffer, OP_PRICE, 2, 2, 2);
            unsigned int greatest = unary(buffer, OP_HIGHEST, rule->first, high, rule->first);
            unsigned int least = unary(buffer, OP_LOWEST, rule->first, low, rule->first);
            if(entry) b = is_long ? greatest : least;
            else {
                unsigned int sum = pair(buffer, OP_ADD, 0, greatest, least);
                b = pair(buffer, OP_DIV, 0, sum, input(buffer, OP_CONSTANT, 0, 2, 0));
            }
            cross = false;
            break;
        }
        default:
            a = input(buffer, OP_CONTEXT, 4, 0, 0);
            b = input(buffer, OP_CONSTANT, 0, rule->first, 0);
            return pair(buffer, OP_COMPARE, 1, a, b);
    }
    return pair(buffer, cross ? OP_CROSS : OP_COMPARE, cross ? (unsigned int)above : (above ? 0 : 2), a, b);
}

static size_t encode_plan(const GpGenome *genome, PlanBuffer *buffer, unsigned int *complexity)
{
    buffer->used = 36;
    const unsigned int count = genome->direction == 2 ? 2 : 1;
    unsigned int outputs[2][2];
    for(unsigned int side = 0; side < count; side++) {
        bool is_long = genome->direction != 1 && side == 0;
        if(side == 1) buffer->long_nodes = buffer->nodes;
        outputs[side][0] = condition(buffer, &genome->entry, true, is_long);
        outputs[side][1] = condition(buffer, &genome->exit, false, is_long);
        if(genome->filter) {
            unsigned int source = input(buffer, OP_PRICE, 3, 1, 1);
            unsigned int average = unary(buffer, OP_EMA, genome->filter, source, 2 * genome->filter);
            unsigned int trend = pair(buffer, OP_COMPARE, is_long ? 0 : 2, source, average);
            outputs[side][0] = pair(buffer, OP_AND, 0, outputs[side][0], trend);
        }
    }
    buffer->long_nodes = 0;
    const unsigned int protection = genome->stop_multiple
        ? input(buffer, OP_ATR, 1, genome->stop_period, 2 * genome->stop_period) : UINT32_MAX;
    if(buffer->invalid) return 0;
    unsigned int warmup = genome->stop_multiple ? buffer->warmup[protection] : 0;
    for(unsigned int side = 0; side < count; side++) {
        for(unsigned int action = 0; action < 2; action++) {
            unsigned int node = outputs[side][action];
            if(buffer->warmup[node] > warmup) warmup = buffer->warmup[node];
            bytes32(buffer, node);
            bytes32(buffer, action + 1);
            bytes32(buffer, genome->direction != 1 && side == 0 ? 1 : UINT32_MAX);
            bytes32(buffer, action == 0 ? side : UINT32_MAX);
            bytes32(buffer, LAB_MARKET_ORDER);
            bytes32(buffer, UINT32_MAX);
        }
    }
    const unsigned int size = buffer->used;
    buffer->used = 0;
    bytes32(buffer, warmup);
    bytes32(buffer, buffer->nodes);
    bytes32(buffer, 2 * count);
    bytes32(buffer, 2);
    bytes32(buffer, protection);
    bytes32(buffer, 1);
    bytes32(buffer, 0);
    bytes64(buffer, 0);
    *complexity = buffer->logical_nodes;
    return size;
}

LabPlan *gp_compile_identified(const GpGenome *genome, unsigned int *complexity, const LabRisk *risk, char strategy[65])
{
    PlanBuffer buffer = {0};
    size_t size = encode_plan(genome, &buffer, complexity);
    if(strategy && (!size || !mgen_final_key(buffer.bytes,size,risk,strategy))) strategy[0]=0;
    return size ? lab_plan_prepare(buffer.bytes, size) : NULL;
}

LabPlan *gp_compile(const GpGenome *genome, unsigned int *complexity)
{
    return gp_compile_identified(genome,complexity,NULL,NULL);
}

bool gp_export_plan(const GpGenome *genome, unsigned char **bytes, size_t *length, unsigned int *complexity)
{
    PlanBuffer buffer = {0};
    size_t size = encode_plan(genome, &buffer, complexity);
    *bytes = size ? malloc(size) : NULL;
    *length = *bytes ? size : 0;
    if(!*bytes) return false;
    memcpy(*bytes, buffer.bytes, size);
    return true;
}

LabRisk gp_strategy_risk(const GpContract *contract, const GpGenome *genome)
{
    LabRisk risk = contract->risk;
    risk.max_lot = risk.fixed_lot = 0;
    risk.risk_pct = genome->stop_multiple && !gp_risk_allowed(contract->risk_domain,genome->risk_bp) ? NAN : genome->risk_bp / 100.0;
    risk.stop_points = risk.target_points = 0;
    risk.stop_atr_multiple = genome->stop_multiple / 4.0;
    risk.target_r_multiple = genome->target / 4.0;
    return risk;
}

static json_object *expression_json(const GpNode *tree, size_t index)
{


    const GpNode node = tree[index];
    json_object *output = json_object_new_object();
    if(node.op == GP_PRICE) {
        json_object_object_add(output, "feature", json_object_new_string(hint_prices[node.operand]));
    } else if(node.op == GP_VALUE) {
        json_object_object_add(output, "value", json_object_new_double(literal(node.operand)));
    } else {
        json_object *args = json_object_new_array_ext(2);
        json_object_array_add(args, expression_json(tree, 2 * index + 1));
        if(arity(node.op) == 2) json_object_array_add(args, expression_json(tree, 2 * index + 2));
        if(node.op >= GP_LAG) json_object_array_add(args, json_object_new_int(node.operand));
        json_object_object_add(output, "op", json_object_new_string(hint_ops[node.op - GP_ADD]));
        json_object_object_add(output, "args", args);
    }
    return output;
}

static json_object *rule_json(const GpRule *rule, bool entry)
{

    const char *kind;
    json_object *output = json_object_new_object();
    switch(rule->kind) {
        case GP_FORMULA: {
            kind = "formula";
            json_object *signal = json_object_new_object();
            json_object_object_add(signal, "formula", json_object_new_string("Genetic formula"));
            json_object_object_add(signal, "expression", expression_json(rule->tree, 0));
            json_object_object_add(signal, "threshold", json_object_new_double(literal(rule->second)));
            json_object_object_add(signal, "weight", json_object_new_int(rule->reverse ? -1 : 1));
            json_object_object_add(output, "reference", json_object_new_string(hint_refs[rule->mode]));
            json_object_object_add(output, "signal", signal);
            if(rule->mode) json_object_object_add(output, "period", json_object_new_int(rule->first));
            break;
        }
        case GP_EMA:
            kind = "ema_cross";
            json_object_object_add(output, "fast", json_object_new_int(rule->first));
            json_object_object_add(output, "slow", json_object_new_int(rule->second));
            break;
        case GP_RSI:
            kind = rule->mode ? "rsi_state" : "rsi_cross";
            json_object_object_add(output, "period", json_object_new_int(rule->first));
            json_object_object_add(output, "level", json_object_new_int(rule->second));
            break;
        case GP_CHANNEL:
            kind = entry ? "channel_breakout" : "channel_midpoint";
            json_object_object_add(output, "period", json_object_new_int(rule->first));
            break;
        default:
            kind = "time";
            json_object_object_add(output, "bars", json_object_new_int(rule->first));
            break;
    }
    json_object_object_add(output, "kind", json_object_new_string(kind));
    return output;
}

json_object *gp_descriptor(const GpGenome *genome)
{
    static const char *directions[] = {"long", "short", "both"};
    json_object *descriptor = json_object_new_object();
    json_object_object_add(descriptor, "direction", json_object_new_string(directions[genome->direction]));
    json_object_object_add(descriptor, "entry", rule_json(&genome->entry, true));
    json_object_object_add(descriptor, "exit", rule_json(&genome->exit, false));
    if(genome->stop_multiple) {
        json_object *stop = json_object_new_object();
        json_object_object_add(stop, "period", json_object_new_int(genome->stop_period));
        json_object_object_add(stop, "multiple", json_object_new_double(genome->stop_multiple / 4.0));
        json_object_object_add(descriptor, "stop", stop);
        json_object_object_add(descriptor, "risk_bp", json_object_new_int(genome->risk_bp));
    }
    if(genome->filter) {
        json_object *filter = json_object_new_object();
        json_object_object_add(filter, "kind", json_object_new_string("trend"));
        json_object_object_add(filter, "period", json_object_new_int(genome->filter));
        json_object_object_add(descriptor, "filter", filter);
    }
    if(genome->target) {
        json_object *target = json_object_new_object();
        json_object_object_add(target, "multiple", json_object_new_double(genome->target / 4.0));
        json_object_object_add(descriptor, "target", target);
    }
    return descriptor;
}

static bool dominates(const GpIndividual *left, const GpIndividual *right)
{
    if(left->scored != right->scored) return left->scored;
    return left->profit >= right->profit && left->drawdown <= right->drawdown && left->complexity <= right->complexity
        && (left->profit > right->profit || left->drawdown < right->drawdown || left->complexity < right->complexity);
}

typedef struct { unsigned int index; double value; } Objective;

static int compare_objective(const void *left, const void *right)
{
    const Objective *a = left, *b = right;
    if(a->value != b->value) return a->value < b->value ? -1 : 1;
    return (a->index > b->index) - (a->index < b->index);
}

enum { RANK_WORD_BITS = 64 };

typedef struct {
    uint64_t dominated;
    unsigned int parents;
} RankCell;

typedef struct {
    const GpIndividual *items;
    size_t count, words;
    RankCell *cells;
} RankGraph;

static void compare_rank_blocks(void *context, size_t block)
{
    RankGraph *graph = context;
    size_t column = 0;
    while(block > column) {
        block -= column + 1;
        column++;
    }
    const size_t row = block;
    const size_t row_start = row * RANK_WORD_BITS, column_start = column * RANK_WORD_BITS;
    size_t rows = graph->count - row_start, columns = graph->count - column_start;
    if(rows > RANK_WORD_BITS) rows = RANK_WORD_BITS;
    if(columns > RANK_WORD_BITS) columns = RANK_WORD_BITS;

    RankCell row_cells[RANK_WORD_BITS] = {0}, column_cells[RANK_WORD_BITS] = {0};
    RankCell *opposite = row == column ? row_cells : column_cells;
    for(size_t i = 0; i < rows; i++) {
        const GpIndividual *a = &graph->items[row_start + i];
        for(size_t j = row == column ? i + 1 : 0; j < columns; j++) {
            const GpIndividual *b = &graph->items[column_start + j];
            if(dominates(a, b)) {
                row_cells[i].dominated |= UINT64_C(1) << j;
                opposite[j].parents++;
            } else if(dominates(b, a)) {
                opposite[j].dominated |= UINT64_C(1) << i;
                row_cells[i].parents++;
            }
        }
    }
    for(size_t i = 0; i < rows; i++) graph->cells[(row_start + i) * graph->words + column] = row_cells[i];
    if(row != column) {
        for(size_t j = 0; j < columns; j++) graph->cells[(column_start + j) * graph->words + row] = column_cells[j];
    }
}

bool gp_rank_parallel(GpIndividual *items, size_t count, GpBatchRunner run, void *pool)
{
    if(!count) return true;
    if(!items || count > GP_MAX_MEMBERS) return false;
    const size_t words = (count + RANK_WORD_BITS - 1) / RANK_WORD_BITS;
    RankGraph graph = { .items = items, .count = count, .words = words };
    graph.cells = malloc(count * words * sizeof(*graph.cells));
    if(!graph.cells) return false;
    const size_t blocks = words * (words + 1) / 2;
    if(run) run(pool, compare_rank_blocks, &graph, blocks);
    else for(size_t i = 0; i < blocks; i++) compare_rank_blocks(&graph, i);

    unsigned int parents[count], front[count], next[count];
    Objective ordered[count];
    size_t length = 0;
    for(size_t i = 0; i < count; i++) {
        items[i].crowding = 0;
        parents[i] = 0;
        for(size_t word = 0; word < words; word++) parents[i] += graph.cells[i * words + word].parents;
        if(!parents[i]) front[length++] = (unsigned int)i;
    }
    for(unsigned int rank = 0; length; rank++) {
        for(size_t i = 0; i < length; i++) items[front[i]].rank = rank;
        for(unsigned int objective = 0; objective < 3; objective++) {
            for(size_t i = 0; i < length; i++) {
                unsigned int index = front[i];
                const GpIndividual *item = &items[index];
                double value = objective == 0 ? item->profit : (objective == 1 ? item->drawdown : item->complexity);
                ordered[i] = (Objective){index, value};
            }
            qsort(ordered, length, sizeof(*ordered), compare_objective);
            double span = ordered[length - 1].value - ordered[0].value;
            if(span > 0 && isfinite(span)) {
                items[ordered[0].index].crowding = INFINITY;
                items[ordered[length - 1].index].crowding = INFINITY;
                for(size_t i = 1; i + 1 < length; i++)
                    items[ordered[i].index].crowding += (ordered[i + 1].value - ordered[i - 1].value) / span;
            }
        }
        size_t next_length = 0;
        for(size_t i = 0; i < length; i++) {
            for(size_t word = 0; word < words; word++) {
                uint64_t members = graph.cells[front[i] * words + word].dominated;
                while(members) {
                    unsigned int j = (unsigned int)(word * RANK_WORD_BITS) + (unsigned int)__builtin_ctzll(members);
                    if(--parents[j] == 0) next[next_length++] = j;
                    members &= members - 1;
                }
            }
        }
        memcpy(front, next, next_length * sizeof(*front));
        length = next_length;
    }
    free(graph.cells);
    return true;
}

bool gp_rank(GpIndividual *items, size_t count)
{
    return gp_rank_parallel(items, count, NULL, NULL);
}

int gp_prefer(const void *left, const void *right)
{
    const GpIndividual *a = left, *b = right;
    if(a->rank != b->rank) return a->rank < b->rank ? -1 : 1;
    if(a->crowding != b->crowding) return a->crowding > b->crowding ? -1 : 1;
    return memcmp(&a->genome, &b->genome, sizeof(a->genome));
}
