#include "market-cache.h"
#ifdef MVGP
#include "mvgp-gpu.h"
#endif

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define EMPTY_VALUE DBL_MAX
#define MathAbs fabs
#define MathMax fmax
#define MathMin fmin
#define MathSqrt sqrt

enum {
    PRICE, CONSTANT, PARAMETER, SMA, EMA, SLOPE, SMA_DIFFERENCE, RSI, ROC, MACD,
    TRUE_RANGE, ATR, STDDEV, RETURN_VOLATILITY, HIGHEST, LOWEST, LAG, DIFFERENCE,
    RETURNS, ABS, MIN, MAX, ADD, SUBTRACT, MULTIPLY, DIVIDE, NORMALIZE, CLAMP,
    BETWEEN, COMPARE, CROSS, AND, OR, XOR, K_OF_N, NOT, SELECT, PERSIST, COUNT_TRUE,
    BARS_SINCE, SEQUENCE, LATCH, TIMEOUT, COOLDOWN, CAPTURE, HYSTERESIS, STATE_MACHINE,
    CONTEXT, EXTERNAL_PRICE, OPERATION_COUNT
};

enum { PRICE_OPEN, PRICE_HIGH, PRICE_LOW, PRICE_CLOSE };
enum { SMA_LANES = 8, SMA_BATCH_MIN_PERIOD = 4 * SMA_LANES, MAX_PERIOD = 1000 };

typedef struct {
    double prefix[SMA_LANES];
    int64_t next_group;
    bool missing;
} SmaBatch;
enum { MAX_NODES = 129, MAX_INPUTS = 24, MAX_ACTIONS = 24, MAX_TRANSITIONS = 24 };
enum { ENTRY = 1, EXIT = 2 };
enum { SAME_BAR = 1, REJECT_CONFLICT = 2, BUILDER_EXECUTION = 4 };
enum { CONTEXT_UNREALIZED_PROFIT = 6 };

typedef struct {
    int32_t from, to;
    uint32_t when;
} Transition;

typedef struct {
    uint32_t opcode, inputs, transitions;
    int32_t option;
    double number;
    uint8_t refs[MAX_INPUTS];
    Transition *rules;
    LabCachedSignal *cached_signal;
    const double *series;
    unsigned int formula_warmup;
    bool cached_formula;
    uint8_t sma_slot;
} Instruction;

typedef struct {
    uint32_t node;
    int32_t kind, side, branch, order_type, price_node;
} Action;

typedef struct {
    const double *series;
    uint16_t node;
} SeriesInput;

typedef struct {
    uint16_t nodes[MAX_NODES], count;
    bool shorter;
} PhaseNodes;

struct LabPlan {
    uint32_t warmup, nodes, actions, flags;
    int32_t protection;
    uint32_t max_positions, pending_expiry;
    double trailing_stop;
    double commission_per_side;
    LabDrawdownStop *drawdown_stop;
    unsigned int external_slots;
    uint16_t reachable_nodes[MAX_NODES], reachable_count, hot_nodes[MAX_NODES], hot_count;
    PhaseNodes entry_phase, exit_phase;
    SeriesInput series_inputs[MAX_NODES];
    uint16_t series_count;
    const LabMarket *external[LAB_MAX_EXTERNAL + 1];
    size_t history, column;
    int step;
    bool has_transitions, reads_context_profit;
    Action outputs[MAX_ACTIONS];
    const LabBar *bars;
    const LabBar *cached_bars;
    LabCachedMarket *close_series_market;
    size_t current;
    LabContext context;
    double state_a[MAX_NODES], state_b[MAX_NODES];
    int age[MAX_NODES];
    bool ready[MAX_NODES];
    double *values, *row;
    SmaBatch *sma_batches;
    uint16_t sma_count;
    Instruction instructions[];
};

_Static_assert(MAX_NODES - 1 <= UINT8_MAX, "node references must fit in a byte");

typedef struct {
    const unsigned char *data;
    size_t length;
} Reader;

static _Thread_local LabPlan *active;

static bool take(Reader *reader, void *target, size_t size)
{
    if(size > reader->length) return false;
    memcpy(target, reader->data, size);
    reader->data += size;
    reader->length -= size;
    return true;
}

static bool valid_instruction(const Instruction *node)
{
    if(node->opcode >= OPERATION_COUNT || node->inputs > MAX_INPUTS || node->transitions > MAX_TRANSITIONS
        || !isfinite(node->number) || (node->opcode != STATE_MACHINE && node->transitions != 0)) return false;

    switch(node->opcode) {
        case CONSTANT: case PARAMETER: case TRUE_RANGE: return node->inputs == 0;
        case PRICE: return node->inputs == 0 && node->option >= PRICE_OPEN && node->option <= PRICE_CLOSE
            && node->number >= 1 && node->number <= 1000 && floor(node->number) == node->number;
        case EXTERNAL_PRICE: return node->inputs == 0 && node->option >= 256
            && (node->option >> 8) <= LAB_MAX_EXTERNAL && (node->option & 255) <= PRICE_CLOSE
            && node->number >= 1 && node->number <= 1000 && floor(node->number) == node->number;
        case CONTEXT: return node->inputs == 0 && node->option >= 0 && node->option <= 7;
        case ABS: case NOT: return node->inputs == 1;
        case SMA_DIFFERENCE: case MACD: case DIFFERENCE: case MIN: case MAX: case ADD:
        case SUBTRACT: case MULTIPLY: case DIVIDE: case NORMALIZE: return node->inputs == 2;
        case COMPARE: return node->inputs == 2 && node->option >= 0 && node->option <= 5;
        case CROSS: case LATCH: return node->inputs == 2 && (node->option == 0 || node->option == 1);
        case CAPTURE: return node->inputs == 2 || node->inputs == 3;
        case SELECT: case CLAMP: case BETWEEN: case HYSTERESIS: return node->inputs == 3;
        case AND: case OR: case XOR: return node->inputs >= 2;
        case STATE_MACHINE: return node->inputs >= 1 && node->transitions >= 1
            && node->option >= 0 && node->option <= 63;
        default: break;
    }

    if(node->number < 1 || node->number > MAX_PERIOD || floor(node->number) != node->number) return false;
    switch(node->opcode) {
        case ATR: return node->inputs == 0 && (node->option == 0 || node->option == 1);
        case K_OF_N: return node->inputs >= 2 && node->number <= node->inputs;
        case SEQUENCE: return (node->inputs == 2 || node->inputs == 3) && node->option >= 0 && node->option <= 3;
        default: return node->inputs == 1;
    }
}

static bool read_plan(LabPlan *plan, Reader *reader)
{
    if(!take(reader, &plan->actions, sizeof(plan->actions)) || !take(reader, &plan->flags, sizeof(plan->flags))
        || !take(reader, &plan->protection, sizeof(plan->protection))
        || !take(reader, &plan->max_positions, sizeof(plan->max_positions))
        || !take(reader, &plan->pending_expiry, sizeof(plan->pending_expiry))
        || !take(reader, &plan->trailing_stop, sizeof(plan->trailing_stop))) return false;
    if(plan->actions == 0 || plan->actions > MAX_ACTIONS || (plan->flags & ~(SAME_BAR | REJECT_CONFLICT | BUILDER_EXECUTION)) != 0
        || plan->protection < -1 || plan->protection >= (int32_t)plan->nodes
        || plan->max_positions == 0 || plan->max_positions > LAB_MAX_POSITIONS || plan->pending_expiry > 1000
        || !isfinite(plan->trailing_stop) || plan->trailing_stop < 0) return false;

    for(uint32_t index = 0; index < plan->nodes; index++) {
        Instruction *node = &plan->instructions[index];
        if(!take(reader, &node->opcode, sizeof(node->opcode)) || !take(reader, &node->option, sizeof(node->option))
            || !take(reader, &node->number, sizeof(node->number)) || !take(reader, &node->inputs, sizeof(node->inputs))
            || !take(reader, &node->transitions, sizeof(node->transitions)) || !valid_instruction(node)) return false;
        for(uint32_t i = 0; i < node->inputs; i++) {
            uint32_t ref;
            if(!take(reader, &ref, sizeof(ref)) || ref >= index) return false;
            node->refs[i] = (uint8_t)ref;
        }
        if(node->opcode == EXTERNAL_PRICE) plan->external_slots |= 1u << (node->option >> 8);
        if(node->opcode == CONTEXT && node->option == CONTEXT_UNREALIZED_PROFIT) plan->reads_context_profit = true;
        if(node->transitions) {
            node->rules = malloc(node->transitions * sizeof(*node->rules));
            if(!node->rules) return false;
            plan->has_transitions = true;
        }
        for(uint32_t i = 0; i < node->transitions; i++) {
            Transition *step = &node->rules[i];
            if(!take(reader, &step->from, sizeof(step->from)) || !take(reader, &step->to, sizeof(step->to))
                || !take(reader, &step->when, sizeof(step->when)) || step->from < 0 || step->from > 63
                || step->to < 0 || step->to > 63 || step->when >= index) return false;
        }
    }
    if(plan->protection >= 0 && plan->instructions[plan->protection].opcode != ATR) return false;

    int entry_directions[MAX_ACTIONS] = {0};
    int branches = 0;
    for(uint32_t index = 0; index < plan->actions; index++) {
        Action *action = &plan->outputs[index];
        if(!take(reader, &action->node, sizeof(action->node)) || !take(reader, &action->kind, sizeof(action->kind))
            || !take(reader, &action->side, sizeof(action->side)) || !take(reader, &action->branch, sizeof(action->branch))
            || !take(reader, &action->order_type, sizeof(action->order_type)) || !take(reader, &action->price_node, sizeof(action->price_node))
            || action->node >= plan->nodes || (action->side != 1 && action->side != -1)
            || action->order_type < LAB_MARKET_ORDER || action->order_type > LAB_STOP_ORDER
            || (action->order_type == LAB_MARKET_ORDER ? action->price_node != -1
                : action->price_node < 0 || action->price_node >= (int32_t)plan->nodes)) return false;
        if(action->kind == ENTRY) {
            if(action->branch != branches) return false;
            entry_directions[branches++] = action->side;
        } else if(action->kind != EXIT || action->order_type != LAB_MARKET_ORDER || action->branch < -1 || action->branch >= branches
            || (action->branch >= 0 && entry_directions[action->branch] != action->side)) return false;
    }
    return branches > 0 && reader->length == 0;
}

#ifdef MVGP
static void compact_price_nodes(LabPlan *plan)
{
    uint8_t remap[MAX_NODES];
    uint32_t count = 0;
    for(uint32_t i = 0; i < plan->nodes; i++) {
        Instruction *node = &plan->instructions[i];
        for(uint32_t j = 0; j < node->inputs; j++) node->refs[j] = remap[node->refs[j]];
        for(uint32_t j = 0; j < node->transitions; j++) node->rules[j].when = remap[node->rules[j].when];

        if(node->opcode == DIVIDE) {
            const Instruction *left = &plan->instructions[node->refs[0]];
            const Instruction *right = &plan->instructions[node->refs[1]];
            if(left->opcode == PRICE && right->opcode == CONSTANT && right->number == 1.0) {
                remap[i] = node->refs[0];
                continue;
            }
        }

        uint32_t index = count;
        if(node->opcode == PRICE || node->opcode == CONSTANT) {
            for(uint32_t j = 0; j < count; j++) {
                const Instruction *prior = &plan->instructions[j];
                if(prior->opcode == node->opcode && prior->option == node->option &&
                   memcmp(&prior->number, &node->number, sizeof(node->number)) == 0) {
                    index = j;
                    break;
                }
            }
        }
        remap[i] = (uint8_t)index;
        if(index == count) plan->instructions[count++] = *node;
    }
    for(uint32_t i = 0; i < plan->actions; i++) {
        Action *action = &plan->outputs[i];
        action->node = remap[action->node];
        if(action->price_node >= 0) action->price_node = remap[action->price_node];
    }
    if(plan->protection >= 0) plan->protection = remap[plan->protection];
    plan->nodes = count;
}
#endif

LabPlan *lab_plan_prepare(const unsigned char *payload, size_t size)
{
    Reader reader = { payload, size };
    uint32_t warmup, nodes;
    if(!take(&reader, &warmup, sizeof(warmup)) || !take(&reader, &nodes, sizeof(nodes))
        || warmup > 2400 || nodes == 0 || nodes > MAX_NODES) return NULL;
    LabPlan *plan = calloc(1, sizeof(*plan) + nodes * sizeof(Instruction));
    if(!plan) return NULL;
    plan->warmup = warmup;
    plan->nodes = nodes;
    if(!read_plan(plan, &reader)) {
        lab_plan_free(plan);
        return NULL;
    }
#ifdef MVGP
    compact_price_nodes(plan);
#endif
    plan->history = plan->warmup + 2;
    if(plan->history < 3) plan->history = 3;
    if(plan->history > 1002) plan->history = 1002;
    plan->values = malloc(plan->nodes * plan->history * sizeof(*plan->values));
    if(!plan->values) {
        lab_plan_free(plan);
        return NULL;
    }
    for(uint32_t i = 0; i < plan->nodes; i++) {
        Instruction *node = &plan->instructions[i];
        if(node->opcode == SMA && node->number >= SMA_BATCH_MIN_PERIOD && node->number <= plan->history)
            node->sma_slot = (uint8_t)plan->sma_count++;
    }
    if(plan->sma_count) {
        plan->sma_batches = calloc(plan->sma_count, sizeof(*plan->sma_batches));
        if(!plan->sma_batches) {
            lab_plan_free(plan);
            return NULL;
        }
    }
    plan->row = plan->values;
    return plan;
}

void lab_plan_free(LabPlan *plan)
{
    if(!plan) return;
    if(plan->has_transitions)
        for(uint32_t i = 0; i < plan->nodes; i++) free(plan->instructions[i].rules);
    free(plan->sma_batches);
    free(plan->values);
    free(plan);
}

void lab_plan_activate(LabPlan *plan)
{
    active = plan;
}

static int breakout_period(const LabPlan *plan, uint32_t output, uint32_t extreme, int price, int comparison)
{
    const Instruction *condition = &plan->instructions[output];
    if(condition->opcode != COMPARE || condition->option != comparison) return 0;
    const Instruction *close = &plan->instructions[condition->refs[0]];
    const Instruction *window = &plan->instructions[condition->refs[1]];
    if(close->opcode != PRICE || close->option != PRICE_CLOSE || close->number != 1 || window->opcode != extreme)
        return 0;
    const Instruction *source = &plan->instructions[window->refs[0]];
    if(source->opcode != PRICE || source->option != price || source->number != 2) return 0;
    return (int)window->number;
}

bool lab_plan_breakout(const LabPlan *plan, LabBreakoutRules *rules)
{
    if(plan->actions != 2 || plan->protection >= 0 || plan->max_positions != 1 || plan->trailing_stop > 0) return false;
    const Action *entry = &plan->outputs[0], *exit = &plan->outputs[1];
    if(entry->kind != ENTRY || exit->kind != EXIT || entry->side != 1 || exit->side != 1
        || entry->order_type != LAB_MARKET_ORDER) return false;
    int entry_period = breakout_period(plan, entry->node, HIGHEST, PRICE_HIGH, 0);
    int exit_period = breakout_period(plan, exit->node, LOWEST, PRICE_LOW, 2);
    if(!entry_period || !exit_period) return false;
    *rules = (LabBreakoutRules){ entry_period, exit_period, entry->branch, (plan->flags & SAME_BAR) != 0 };
    return true;
}

unsigned int lab_plan_external_slots(const LabPlan *plan)
{
    return plan->external_slots;
}

void lab_plan_attach(LabPlan *plan, unsigned int slot, const LabMarket *market)
{
    if(slot > 0 && slot <= LAB_MAX_EXTERNAL) plan->external[slot] = market;
}

void lab_plan_cache_volatility(LabPlan *plan, LabCachedMarket *shared)
{
    const LabMarket *market = lab_cache_market(shared);
    for(uint32_t i = 0; i < plan->nodes; i++) {
        Instruction *mean = &plan->instructions[i];
        if(mean->opcode != SMA || mean->number > plan->history) continue;
        const Instruction *lag = &plan->instructions[mean->refs[0]];
        if(lag->opcode != LAG || lag->number != 1) continue;
        Instruction *deviation = &plan->instructions[lag->refs[0]];
        if(deviation->opcode != STDDEV || deviation->number != mean->number) continue;
        const Instruction *price = &plan->instructions[deviation->refs[0]];
        if(price->opcode != PRICE || price->option != PRICE_CLOSE || price->number != 1) continue;
        mean->cached_signal = lab_cache_volatility(shared, (int)mean->number);
        if(mean->cached_signal) {
            deviation->series = lab_cache_values(mean->cached_signal);
            mean->series = deviation->series + market->count;
            plan->cached_bars = market->bars;
        }
    }
}

typedef struct {
    uint64_t number;
    uint16_t opcode, option, refs[2];
} FormulaOp;

typedef struct {
    LabPlan *plan;
    size_t length;
    uint16_t nodes[MAX_NODES], mapped[MAX_NODES];
    unsigned int warmup[MAX_NODES];
    FormulaOp ops[MAX_NODES];
} FormulaProgram;

size_t lab_plan_max_formula_key_bytes(void)
{
    return sizeof(((FormulaProgram *)0)->ops);
}

static bool formula_operator(uint32_t opcode)
{
    switch(opcode) {
        case ABS: case LAG: case SMA: case ADD: case SUBTRACT: case MULTIPLY: case DIVIDE: case MIN: case MAX:
#ifdef MGEN4_CPU
        case COMPARE: case CROSS: case NOT: case AND: case OR: case XOR:
#endif
            return true;
        default:
            return false;
    }
}

static uint16_t append_formula(FormulaProgram *program, uint32_t index)
{
    if(program->mapped[index]) return program->mapped[index];
    const Instruction *node = &program->plan->instructions[index];
    if(node->opcode != PRICE && node->opcode != CONSTANT && !formula_operator(node->opcode)) return 0;
    if(node->inputs > 2) return 0;
    FormulaOp op = {.opcode = (uint16_t)node->opcode, .option = (uint16_t)node->option};
    memcpy(&op.number, &node->number, sizeof(op.number));
    unsigned int warmup = node->opcode == PRICE ? (unsigned int)node->number : 0;
    for(uint32_t i = 0; i < node->inputs; i++) {
        uint16_t ref = append_formula(program, node->refs[i]);
        if(!ref) return 0;
        op.refs[i] = ref;
        if(warmup < program->warmup[ref-1]) warmup = program->warmup[ref-1];
    }
    if(node->opcode == SMA || node->opcode == LAG) {
        unsigned int lag = (unsigned int)node->number - (node->opcode == SMA);
        if(lag >= program->plan->history) return 0;
        warmup += lag;
    }
#ifdef MGEN4_CPU
    if(node->opcode == CROSS) warmup++;
#endif
    size_t slot = program->length++;
    program->ops[slot] = op;
    program->nodes[slot] = (uint16_t)index;
    program->warmup[slot] = warmup;
    return program->mapped[index] = (uint16_t)(slot + 1);
}

static void build_formula(const LabMarket *market, void *context, double *series);

static bool price_sma_key(const FormulaProgram *program, FormulaOp key[2])
{
    size_t root = program->length - 1;
    const Instruction *mean = &program->plan->instructions[program->nodes[root]];
    if(mean->opcode != SMA || program->length <= 2) return false;
    unsigned int index = mean->refs[0];
    for(;;) {
        const Instruction *input = &program->plan->instructions[index];
        if(input->opcode == PRICE) {
            double shift = program->warmup[root] - ((unsigned int)mean->number - 1);
            key[0] = program->ops[program->mapped[index] - 1];
            memcpy(&key[0].number, &shift, sizeof(shift));
            key[1] = program->ops[root];
            key[1].refs[0] = 1;
            return true;
        }
        if(input->opcode == DIVIDE) {
            const Instruction *divisor = &program->plan->instructions[input->refs[1]];
            if(divisor->opcode != CONSTANT || divisor->number != 1) return false;
        } else if(input->opcode != LAG) return false;
        index = input->refs[0];
    }
}

static void bind_formula(LabPlan *plan, uint32_t index, LabCachedMarket *shared)
{
    Instruction *node = &plan->instructions[index];
    if(node->opcode == DIVIDE) {
        const Instruction *lhs = &plan->instructions[node->refs[0]], *rhs = &plan->instructions[node->refs[1]];
        if(lhs->opcode == PRICE && rhs->opcode == CONSTANT && rhs->number == 1) return;
    }
    FormulaProgram program = {.plan = plan};
    uint16_t root = append_formula(&program, index);
    if(!root) return;
    bool full_formula = false;
    for(uint32_t i = index + 1; i < plan->nodes && !full_formula; i++) {
        const Instruction *parent = &plan->instructions[i];
        if(parent->opcode == COMPARE || parent->opcode == CROSS)
            full_formula = parent->refs[0] == index || parent->refs[1] == index;
    }
#ifdef MGEN4_CPU
    for(uint32_t i = 0; i < plan->actions && !full_formula; i++)
        full_formula = plan->outputs[i].node == index;
#endif
    FormulaOp price_sma[2];
    bool is_price_sma = price_sma_key(&program, price_sma);
    bool cheap_on_first_use = false;
#ifdef MGEN4_CPU
    cheap_on_first_use = node->opcode != SMA && node->opcode != LAG;
    for(size_t i = 0; cheap_on_first_use && i < program.length; i++) {
        const Instruction *part = &plan->instructions[program.nodes[i]];
        if(part->opcode == SMA && !part->cached_formula) cheap_on_first_use = false;
    }
#endif
    node->cached_signal = lab_cache_formula(shared, is_price_sma ? price_sma : program.ops,
                                           is_price_sma ? sizeof(price_sma) : program.length * sizeof(*program.ops), full_formula,
                                           cheap_on_first_use, true, build_formula, &program);
    if(node->cached_signal) {
        node->formula_warmup = program.warmup[root-1];
        node->cached_formula = true;
    }
}

#ifndef LAB_REPLAY
enum PhaseDependency { CURRENT_INPUTS, PRIOR_INPUTS, ACCUMULATED_STATE };

static enum PhaseDependency phase_dependency(uint32_t opcode)
{
    switch(opcode) {
        case PRICE: case EXTERNAL_PRICE: case CONSTANT: case PARAMETER: case TRUE_RANGE: case CONTEXT:
        case ABS: case MIN: case MAX: case ADD: case SUBTRACT: case MULTIPLY: case DIVIDE:
        case DIFFERENCE: case SMA_DIFFERENCE: case MACD: case NORMALIZE: case CLAMP: case BETWEEN:
        case COMPARE: case AND: case OR: case XOR: case K_OF_N: case NOT: case SELECT:
            return CURRENT_INPUTS;
        case LAG: case CROSS: case SLOPE: case RETURNS: case ROC: case STDDEV: case RETURN_VOLATILITY:
        case HIGHEST: case LOWEST: case PERSIST: case COUNT_TRUE:
            return PRIOR_INPUTS;
        default: return ACCUMULATED_STATE;
    }
}

static void prepare_phase_nodes(LabPlan *plan, const uint16_t *indices, uint16_t count)
{
    if(plan->max_positions != 1) return;
    unsigned char phases[MAX_NODES] = {0};
    for(uint32_t i = 0; i < plan->actions; i++) {
        const Action *action = &plan->outputs[i];
        phases[action->node] |= action->kind;
        if(action->price_node >= 0) phases[action->price_node] |= ENTRY;
    }
    if(plan->protection >= 0) phases[plan->protection] |= ENTRY | EXIT;
    for(uint16_t j = count; j > 0; j--) {
        unsigned i = indices[j-1];
        const Instruction *node = &plan->instructions[i];
        const enum PhaseDependency dependency = phase_dependency(node->opcode);
        if(dependency == ACCUMULATED_STATE) phases[i] = ENTRY | EXIT;
        unsigned char inputs = dependency == CURRENT_INPUTS ? phases[i] : ENTRY | EXIT;
        for(uint32_t k = 0; k < node->inputs; k++) phases[node->refs[k]] |= inputs;
        for(uint32_t k = 0; k < node->transitions; k++) phases[node->rules[k].when] |= inputs;
    }
    plan->entry_phase.count = plan->exit_phase.count = 0;
    for(uint16_t j = 0; j < count; j++) {
        unsigned i = indices[j];
        if(phases[i] & ENTRY) plan->entry_phase.nodes[plan->entry_phase.count++] = i;
        if(phases[i] & EXIT) plan->exit_phase.nodes[plan->exit_phase.count++] = i;
    }
    plan->entry_phase.shorter = plan->entry_phase.count < count;
    plan->exit_phase.shorter = plan->exit_phase.count < count;
}
#endif

static uint16_t execution_nodes(LabPlan *plan, bool use_cached, uint16_t indices[MAX_NODES])
{
    bool needed[MAX_NODES] = {false};
    for(uint32_t i = 0; i < plan->actions; i++) {
        needed[plan->outputs[i].node] = true;
        if(plan->outputs[i].price_node >= 0) needed[plan->outputs[i].price_node] = true;
    }
    if(plan->protection >= 0) needed[plan->protection] = true;
    for(uint32_t i = plan->nodes; i > 0; i--) {
        const Instruction *node = &plan->instructions[i-1];
        if(!needed[i-1]) continue;
        if(use_cached && node->cached_signal && (!node->cached_formula || node->formula_warmup <= plan->warmup))
            continue;
        for(uint32_t k = 0; k < node->inputs; k++) needed[node->refs[k]] = true;
        for(uint32_t k = 0; k < node->transitions; k++) needed[node->rules[k].when] = true;
    }
    uint16_t count = 0;
    if(use_cached) plan->series_count = 0;
    for(uint32_t i = 0; i < plan->nodes; i++) {
        if(!needed[i]) continue;
        const Instruction *node = &plan->instructions[i];
        if(use_cached && node->cached_signal) {
            unsigned int required = UINT32_MAX;
            if(node->cached_formula) required = node->formula_warmup;
            else if(node->opcode == HIGHEST || node->opcode == LOWEST || node->opcode == ATR)
                required = (unsigned int)node->number + 1;
            if(required <= plan->warmup) {
                plan->series_inputs[plan->series_count++] = (SeriesInput){node->series, (uint16_t)i};
                continue;
            }
        }
        indices[count++] = (uint16_t)i;
    }
#ifndef LAB_REPLAY
    prepare_phase_nodes(plan, indices, count);
#endif
    return count;
}

void lab_plan_cache_gp_indicators(LabPlan *plan, LabCachedMarket *shared)
{
    plan->reachable_count = execution_nodes(plan, false, plan->reachable_nodes);
    for(uint16_t j = 0; j < plan->reachable_count; j++) {
        uint16_t i = plan->reachable_nodes[j];
        Instruction *node = &plan->instructions[i];
        int period = (int)node->number;
        if(node->opcode == ATR && node->option == 1) {
            node->cached_signal = lab_cache_atr_sma(shared, period);
        } else if(node->opcode == HIGHEST || node->opcode == LOWEST) {
            const Instruction *price = &plan->instructions[node->refs[0]];
            bool highest = node->opcode == HIGHEST;
            if(period > (int)plan->history || price->opcode != PRICE || price->number != 2 ||
                price->option != (highest ? PRICE_HIGH : PRICE_LOW)) continue;
            node->cached_signal = lab_cache_channel(shared, period, highest);
        } else if(formula_operator(node->opcode)) {
            bind_formula(plan, i, shared);
        } else continue;
        if(node->cached_signal) {
            node->series = lab_cache_window_values(node->cached_signal, shared);
            plan->cached_bars = lab_cache_market(shared)->bars;
        }
    }
    if(plan->cached_bars) {
        plan->hot_count = execution_nodes(plan, true, plan->hot_nodes);
        if(plan->hot_count == plan->nodes) plan->hot_count = 0;
    }
    if(plan->reachable_count == plan->nodes) plan->reachable_count = 0;
}

void lab_plan_release_volatility(LabPlan *plan)
{
    plan->reachable_count = 0;
    plan->entry_phase.shorter = plan->exit_phase.shorter = false;
    if(!plan->cached_bars) return;
    for(uint32_t i = 0; i < plan->nodes; i++) {
        Instruction *node = &plan->instructions[i];
        if(node->cached_signal) lab_cache_release_indicator(node->cached_signal);
        node->cached_signal = NULL;
        node->series = NULL;
        node->cached_formula = false;
    }
    plan->cached_bars = NULL;
    plan->hot_count = 0;
    plan->series_count = 0;
}

static bool GraphKnown(double value)
{
    return value != EMPTY_VALUE && isfinite(value);
}

static double GraphValue(int node, int lag)
{
    if(lag < 0 || lag > active->step || (size_t)lag >= active->history) return EMPTY_VALUE;
    if(!lag) return active->row[node];
    size_t column = active->column;
    if(column < (size_t)lag) column += active->history;
    return active->values[(column - (size_t)lag) * active->nodes + (size_t)node];
}

static void graph_column(LabPlan *plan, size_t column)
{
    plan->column = column;
    plan->row = plan->values + column * plan->nodes;
}

#ifdef LAB_REPLAY
double lab_plan_value(unsigned int node, int lag)
{
    return node < active->nodes ? GraphValue((int)node, lag) : EMPTY_VALUE;
}
#endif

static double price_value(const LabBar *bar, int field)
{
    switch(field) {
        case PRICE_OPEN: return bar->open;
        case PRICE_HIGH: return bar->high;
        case PRICE_LOW: return bar->low;
        case PRICE_CLOSE: return bar->close;
    }
    return EMPTY_VALUE;
}

static double GraphPrice(int field, int shift)
{
    if(shift < 1 || (size_t)shift > active->current) return EMPTY_VALUE;
    return price_value(&active->bars[active->current - (size_t)shift], field);
}

static double external_price(int option, int shift)
{
    const LabMarket *market = active->external[option >> 8];
    if(!market) return EMPTY_VALUE;
    const int64_t closing_boundary = active->bars[active->current].time;
    size_t first = 0, last = market->count;
    while(first < last) {
        size_t middle = first + (last - first) / 2;
        if(market->bars[middle].time < closing_boundary) first = middle + 1;
        else last = middle;
    }
    return first < (size_t)shift ? EMPTY_VALUE : price_value(&market->bars[first - (size_t)shift], option & 255);
}

#define graph_state_a (active->state_a)
#define graph_state_b (active->state_b)
#define graph_age (active->age)
#define graph_ready (active->ready)
#define graph_step (active->step)
#include "graph-primitives.inc"
#undef graph_state_a
#undef graph_state_b
#undef graph_age
#undef graph_ready
#undef graph_step

void lab_plan_build_volatility(const LabMarket *market, int period, double *values)
{
    double history[2 * period];
    LabPlan scratch = { .values = history, .history = (size_t)period, .nodes = 2 };
    LabPlan *previous = active;
    active = &scratch;
    for(size_t i = 0; i < market->count; i++) {
        scratch.step = (int)i;
        graph_column(&scratch, i % scratch.history);
        scratch.row[0] = i ? market->bars[i - 1].close : EMPTY_VALUE;
        scratch.row[1] = i ? values[i - 1] : EMPTY_VALUE;
        values[i] = GraphWindow(0, period, 3);
        values[market->count + i] = GraphWindow(1, period, 0);
    }
    active = previous;
}

void lab_plan_build_atr_sma(const LabMarket *market, int period, double *values)
{
    LabPlan scratch = { .bars = market->bars };
    LabPlan *previous = active;
    active = &scratch;
    double smallest_quote = DBL_MAX;
    for(size_t i = 0; i < market->count; i++) {
        scratch.current = i;
        const double range = GraphRange(0);
        values[i] = GraphKnown(range) ? range : EMPTY_VALUE;
        const LabBar *bar = &market->bars[i];
        const double quotes[] = { fabs(bar->high), fabs(bar->low), fabs(bar->close) };
        for(size_t q = 0; q < sizeof(quotes) / sizeof(*quotes); q++)
            if(quotes[q] > 0 && quotes[q] < smallest_quote) smallest_quote = quotes[q];
    }
    active = previous;

    int exponent;
    frexp(smallest_quote, &exponent);
    const double limit = ldexp(1.0, exponent);
    const double exact_limit = isfinite(limit) ? limit : 0;
    const size_t width = (size_t)period;
    size_t end = market->count;
    while(end) {
        if(values[end - 1] == EMPTY_VALUE) { end--; continue; }
        size_t start = end - 1;
        while(start && values[start - 1] != EMPTY_VALUE) start--;
        bool reuse = false;
        double sum = 0;
        while(end - start >= width) {
            const size_t bar = --end;
            if(!reuse) {
                sum = 0;
                for(size_t lag = 0; lag < width; lag++) sum += values[bar - lag];
            }
            const double leaving = values[bar];
            values[bar] = sum / (double)width;
            reuse = sum < exact_limit && bar >= start + width;
            if(reuse) {
                sum = (sum - leaving) + values[bar - width];
                reuse = sum < exact_limit;
            }
        }
        while(end > start) values[--end] = EMPTY_VALUE;
    }
}

static double cached_value(const Instruction *node)
{
    return node->series[(size_t)(active->bars - active->cached_bars) + active->current];
}

static double cached_window(const Instruction *node, int required_bars)
{
    if(active->step < required_bars - 1 || active->current < (size_t)required_bars) return EMPTY_VALUE;
    return cached_value(node);
}

static double context_value(int field)
{
    const LabContext *context = &active->context;
    switch(field) {
        case 0: return context->side == 0;
        case 1: return context->has_long || context->side == 1;
        case 2: return context->has_short || context->side == -1;
        case 3: return context->last_stop;
        case 7: return context->has_close_reason ? context->last_close_reason : EMPTY_VALUE;
    }
    if(context->side == 0) return EMPTY_VALUE;
    switch(field) {
        case 4: return context->bars_since_fill < 0 ? EMPTY_VALUE : context->bars_since_fill;
        case 5: return context->entry_price;
        case CONTEXT_UNREALIZED_PROFIT: return context->unrealized_profit;
    }
    return EMPTY_VALUE;
}

static double logic(const Instruction *node)
{
    int yes = 0, unknown = 0;
    for(uint32_t i = 0; i < node->inputs; i++) {
        double value = GraphValue((int)node->refs[i], 0);
        yes += value == 1;
        unknown += !GraphKnown(value);
    }
    int count = node->opcode == AND ? (int)node->inputs : node->opcode == K_OF_N ? (int)node->number : 1;
    return GraphLogic(yes, unknown, count, node->opcode == XOR);
}

static double state_machine(const Instruction *node, uint32_t index)
{
    int current = active->ready[index] ? (int)active->state_a[index] : node->option;
    for(uint32_t i = 0; i < node->transitions; i++) {
        const Transition *step = &node->rules[i];
        if(current == step->from && GraphValue((int)step->when, 0) == 1) {
            current = step->to;
            break;
        }
    }
    active->ready[index] = true;
    active->state_a[index] = current;
    return current;
}

static inline void average_prefixes(const double *input, size_t count, double means[SMA_LANES])
{
    for(size_t i = 0; i < count; i++)
        for(size_t j = 0; j < SMA_LANES; j++) means[j] += (input[i+j] - means[j]) / (double)(i+1);
}

static void prepare_sma_batch(SmaBatch *batch, int source, int period)
{
    double input[MAX_PERIOD];
    const LabPlan *plan = active;
    const size_t nodes = plan->nodes, history = plan->history;
    size_t column = plan->column;
    for(int lag = 0; lag < period; lag++) {
        const double value = plan->values[column * nodes + (size_t)source];
        if(!GraphKnown(value)) {
            batch->missing = true;
            batch->next_group = (int64_t)plan->step + period - lag;
            return;
        }
        input[period - 1 - lag] = value;
        column = column ? column - 1 : history - 1;
    }
    memset(batch->prefix, 0, sizeof(batch->prefix));
    average_prefixes(input, (size_t)(period - SMA_LANES + 1), batch->prefix);
    batch->missing = false;
    batch->next_group = (int64_t)plan->step + SMA_LANES;
}

static double graph_sma(const Instruction *node, int source)
{
    int period = (int)node->number;
    if((size_t)period > active->history || active->step < period - 1) return EMPTY_VALUE;
    if(period < SMA_BATCH_MIN_PERIOD || !active->sma_batches) return GraphWindow(source, period, 0);
    SmaBatch *batch = &active->sma_batches[node->sma_slot];
    if(active->step >= batch->next_group) prepare_sma_batch(batch, source, period);
    if(batch->missing) return EMPTY_VALUE;
    size_t lane = (size_t)((int64_t)active->step + SMA_LANES - batch->next_group);
    double mean = batch->prefix[lane];
    for(int lag = SMA_LANES - 2; lag >= 0; lag--) {
        double value = GraphValue(source, lag);
        if(!GraphKnown(value)) return EMPTY_VALUE;
        mean += (value - mean) / (double)(period - lag);
    }
    return mean;
}

static double evaluate(const Instruction *node, int index)
{
    if(node->cached_formula && active->step >= (int)node->formula_warmup &&
        active->current >= node->formula_warmup) return cached_value(node);
    const int first = (int)node->refs[0], second = (int)node->refs[1], third = (int)node->refs[2];
    switch(node->opcode) {
        case PRICE: return GraphPrice(node->option, (int)node->number);
        case EXTERNAL_PRICE: return external_price(node->option, (int)node->number);
        case CONSTANT: case PARAMETER: return node->number;
        case TRUE_RANGE: return GraphRange(0);
        case CONTEXT: return context_value(node->option);
        case STATE_MACHINE: return state_machine(node, (uint32_t)index);
        case AND: case OR: case XOR: case K_OF_N: return logic(node);
        case SMA: return node->series && !node->cached_formula ? cached_window(node, 2 * (int)node->number) : graph_sma(node, first);
        case HIGHEST: case LOWEST: {
            const int period = (int)node->number;
            if(!node->series) return GraphWindow(first, period, node->opcode == HIGHEST ? 1 : 2);
            if(active->step < period - 1 || active->current < (size_t)period + 1) return EMPTY_VALUE;
            return cached_value(node);
        }
        case STDDEV: return node->series ? cached_window(node, (int)node->number) : GraphWindow(first, (int)node->number, 3);
        case RETURN_VOLATILITY: return GraphWindow(first, (int)node->number, 4);
        case EMA: return GraphAverage(index, first, (int)node->number, false);
        case ATR:
            if(node->series)
                return active->current < (size_t)node->number + 1 ? EMPTY_VALUE : cached_value(node);
            return node->option ? GraphAtrSma((int)node->number) : GraphAverage(index, 0, (int)node->number, true);
        case RSI: return GraphRsi(index, first, (int)node->number);
        case LAG: return GraphValue(first, (int)node->number);
        case CROSS: return GraphCross(first, second, node->option != 0);
        case PERSIST: case COUNT_TRUE: return GraphCount(first, (int)node->number, node->opcode == PERSIST);
        default: break;
    }
    const double a = GraphValue(first, 0);
    switch(node->opcode) {
        case ABS: return GraphKnown(a) ? fabs(a) : EMPTY_VALUE;
        case NOT: return GraphKnown(a) ? 1 - a : EMPTY_VALUE;
        case SLOPE: case RETURNS: case ROC: {
            double change = GraphDelta(a, GraphValue(first, (int)node->number), node->opcode != SLOPE);
            return node->opcode == ROC ? GraphPercent(change) : change;
        }
        case BARS_SINCE: return GraphAge(index, a, (int)node->number, 0);
        case TIMEOUT: return GraphAge(index, a, (int)node->number, 1);
        case COOLDOWN: return GraphAge(index, a, (int)node->number, 2);
        default: break;
    }
    const double b = GraphValue(second, 0);
    switch(node->opcode) {
        case ADD: return GraphMath(a, b, 0);
        case SUBTRACT: case DIFFERENCE: case SMA_DIFFERENCE: case MACD: return GraphMath(a, b, 1);
        case MULTIPLY: return GraphMath(a, b, 2);
        case DIVIDE: case NORMALIZE: return GraphMath(a, b, 3);
        case MIN: return GraphMath(a, b, 4);
        case MAX: return GraphMath(a, b, 5);
        case COMPARE: return GraphCompare(a, b, node->option);
        case LATCH: return GraphLatch(index, a, b, node->option != 0);
        default: break;
    }
    const double c = node->inputs == 3 ? GraphValue(third, 0) : 0;
    switch(node->opcode) {
        case CLAMP: case BETWEEN: return GraphBounds(a, b, c, node->opcode == CLAMP);
        case SELECT: return GraphKnown(a) ? (a == 1 ? b : c) : EMPTY_VALUE;
        case SEQUENCE: return GraphSequence(index, a, b, c, (int)node->number, (node->option & 1) != 0, (node->option & 2) != 0);
        case CAPTURE: return GraphCapture(index, a, b, c);
        case HYSTERESIS: return GraphHysteresis(index, a, b, c);
        default: return EMPTY_VALUE;
    }
}

static void average_series(double *series, size_t count, size_t period)
{
#ifdef MVGP
    if(mvgp_gpu_average(series, count, period)) return;
#endif
    size_t end = count;
    while(end) {
        if(series[end - 1] == EMPTY_VALUE) { end--; continue; }
        size_t start = end - 1;
        while(start && series[start - 1] != EMPTY_VALUE) start--;
        size_t first = end - start < period ? end : start + period - 1;
        while(end - first >= SMA_LANES) {
            double means[SMA_LANES] = {0};
            const double *input = series + (end - SMA_LANES - (period - 1));
            average_prefixes(input, period, means);
            end -= SMA_LANES;
            for(size_t j = 0; j < SMA_LANES; j++)
                series[end+j] = GraphKnown(means[j]) ? means[j] : EMPTY_VALUE;
        }
        while(end > first) {
            const double *input = series + (end - period);
            double mean = 0;
            for(size_t i = 0; i < period; i++) mean += (input[i] - mean) / (double)(i+1);
            series[--end] = GraphKnown(mean) ? mean : EMPTY_VALUE;
        }
        while(end > start) series[--end] = EMPTY_VALUE;
    }
}

typedef struct {
    const double *values;
    size_t lag;
    int price;
    double constant;
} FormulaInput;

static bool formula_input(const LabPlan *plan, unsigned index, const LabMarket *market, FormulaInput *input)
{
    *input = (FormulaInput){.price = -1};
    for(;;) {
        const Instruction *node = &plan->instructions[index];
        if(node->cached_formula && node->series && plan->cached_bars == market->bars) {
            if(node->series != lab_cache_values(node->cached_signal)) return false;
            input->values = node->series;
            return true;
        }
        switch(node->opcode) {
            case PRICE:
                input->price = node->option;
                input->lag += (size_t)node->number;
                return true;
            case CONSTANT:
                input->constant = node->number;
                return true;
            case LAG:
                if((size_t)node->number >= plan->history) return false;
                input->lag += (size_t)node->number;
                break;
            case DIVIDE: {
                const Instruction *rhs = &plan->instructions[node->refs[1]];
                if(rhs->opcode != CONSTANT || rhs->number != 1) return false;
                break;
            }
            default:
                return false;
        }
        index = node->refs[0];
    }
}

static const double *formula_input_block(const FormulaInput *input, const LabBar *bars, size_t start,
                                         size_t count, double *buffer)
{
    if(input->values && start >= input->lag) return input->values + (start - input->lag);
    size_t i = 0;
    while(i < count && start + i < input->lag) buffer[i++] = EMPTY_VALUE;
    if(i == count) return buffer;
    const size_t offset = start + i - input->lag;
    if(input->values) memcpy(buffer + i, input->values + offset, (count - i) * sizeof(*buffer));
    else if(input->price >= 0) {
        const LabBar *bar = bars + offset;
        for(; i < count; i++, bar++) {
            double value = price_value(bar, input->price);
            buffer[i] = GraphKnown(value) ? value : EMPTY_VALUE;
        }
    } else for(; i < count; i++) buffer[i] = input->constant;
    return buffer;
}

static bool build_operand_formula(const LabMarket *market, const FormulaProgram *program, double *series)
{
    enum { BLOCK = 256 };
    unsigned index = program->nodes[program->length - 1];
    const LabPlan *plan = program->plan;
    const Instruction *root = &plan->instructions[index];
    if(!formula_operator(root->opcode) || (root->opcode == CROSS && plan->history < 2)) return false;
    FormulaInput left, right;
    if(!formula_input(plan, root->opcode == LAG ? index : root->refs[0], market, &left) ||
       (root->inputs == 2 && !formula_input(plan, root->refs[1], market, &right))) return false;
    if(root->opcode == SMA || root->opcode == LAG) {
        if(root->opcode == SMA && (size_t)root->number > plan->history) return false;
        const double *input = formula_input_block(&left, market->bars, 0, market->count, series);
        if(input != series) memcpy(series, input, market->count * sizeof(*series));
        if(root->opcode == SMA) average_series(series, market->count, (size_t)root->number);
        return true;
    }
    double left_block[BLOCK], right_block[BLOCK], prev_a = EMPTY_VALUE, prev_b = EMPTY_VALUE;
    for(size_t start = 0; start < market->count; start += BLOCK) {
        size_t count = market->count - start < BLOCK ? market->count - start : BLOCK;
        const double *left_values = formula_input_block(&left, market->bars, start, count, left_block);
        const double *right_values = root->inputs == 2 ? formula_input_block(&right, market->bars, start, count, right_block) : NULL;
        for(size_t i = 0; i < count; i++) {
            double a = left_values[i], b = right_values ? right_values[i] : 0, v;
            switch(root->opcode) {
                case ABS: v = GraphKnown(a) ? fabs(a) : EMPTY_VALUE; break;
                case NOT: v = GraphKnown(a) ? 1-a : EMPTY_VALUE; break;
                case ADD: v = GraphMath(a,b,0); break;
                case SUBTRACT: v = GraphMath(a,b,1); break;
                case MULTIPLY: v = GraphMath(a,b,2); break;
                case DIVIDE: v = GraphMath(a,b,3); break;
                case MIN: v = GraphMath(a,b,4); break;
                case MAX: v = GraphMath(a,b,5); break;
                case COMPARE: v = GraphCompare(a,b,root->option); break;
                case CROSS:
                    v = !GraphKnown(a) || !GraphKnown(b) || !GraphKnown(prev_a) || !GraphKnown(prev_b)
                        ? EMPTY_VALUE : root->option ? a>b && prev_a<=prev_b : a<b && prev_a>=prev_b;
                    prev_a = a; prev_b = b;
                    break;
                case AND: case OR: case XOR:
                    v = GraphLogic((a==1)+(b==1), (!GraphKnown(a))+(!GraphKnown(b)),
                                   root->opcode == AND ? 2 : 1, root->opcode == XOR);
                    break;
                default: return false;
            }
            series[start + i] = GraphKnown(v) ? v : EMPTY_VALUE;
        }
    }
    return true;
}

static void build_formula(const LabMarket *market, void *context, double *series)
{
    const FormulaProgram *program = context;
    if(build_operand_formula(market, program, series)) return;
    LabPlan *plan = program->plan;
    const Instruction *root = &plan->instructions[program->nodes[program->length - 1]];
    bool average = root->opcode == SMA;
    const size_t length = program->length - average;
    const uint16_t *nodes = program->nodes;
    const uint16_t output = average ? root->refs[0] : nodes[length - 1];
    const bool same_market = plan->cached_bars == market->bars;
    const Instruction *operand = &plan->instructions[output];
    const double *cached_operand = average && same_market && operand->cached_formula ? operand->series : NULL;
    uint16_t compact[MAX_NODES];
    bool required[MAX_NODES] = {false};
    size_t warmup = 0;
    required[output] = true;
    for(size_t i = length; i > 0; i--) {
        unsigned index = nodes[i - 1];
        const Instruction *node = &plan->instructions[index];
        if(!required[index]) continue;
        if(same_market && node->cached_formula) {
#ifdef MGEN4_CPU
            if(node->series != lab_cache_values(node->cached_signal))
#endif
                if(warmup < node->formula_warmup) warmup = node->formula_warmup;
            continue;
        }
        for(unsigned input = 0; input < node->inputs; input++) required[node->refs[input]] = true;
    }
    size_t selected = 0;
    for(size_t i = 0; i < length; i++) if(required[nodes[i]]) compact[selected++] = nodes[i];
    size_t count = market->count;
    if(cached_operand && warmup < count) count = warmup;
    LabPlan scratch = { .bars = market->bars, .cached_bars = market->bars,
                        .values = plan->values, .history = plan->history, .nodes = plan->nodes };
    LabPlan *previous = active;
    active = &scratch;
    for(size_t bar = 0; bar < count; bar++) {
        scratch.step = (int)bar;
        scratch.current = bar;
        graph_column(&scratch, bar % scratch.history);
        const uint16_t *needed = bar < warmup ? nodes : compact;
        size_t needed_count = bar < warmup ? length : selected;
        for(size_t i = 0; i < needed_count; i++) {
            int index = needed[i];
            const Instruction *node = &plan->instructions[index];
            double value = same_market && node->cached_formula && bar >= warmup
                ? node->series[bar] : evaluate(node, index);
            if(!GraphKnown(value)) value = EMPTY_VALUE;
            scratch.row[index] = value;
        }
        series[bar] = scratch.row[output];
    }
    active = previous;
    if(count < market->count) memcpy(series + count, cached_operand + count, (market->count - count) * sizeof(*series));
    if(average) average_series(series, market->count, (size_t)root->number);
}

typedef struct {
    FormulaProgram program;
    size_t origin;
} CloseSeries;

static void build_close_series(const LabMarket *market, void *context, double *series)
{
    CloseSeries *request = context;
    size_t origin = request->origin;
    for(size_t i = 0; i < origin; i++) series[i] = EMPTY_VALUE;
    const LabMarket history = {.bars = market->bars + origin, .count = market->count - origin};
    build_formula(&history, &request->program, series + origin);
}

static void cache_close_smoothers(LabPlan *plan, const LabBar *bars, size_t current)
{
    LabCachedMarket *shared = plan->close_series_market;
    plan->close_series_market = NULL;
    const LabMarket *market = lab_cache_market(shared);
    size_t first = (size_t)(bars - market->bars) + current;
    CloseSeries request = {.program = {.plan = plan, .length = 2}, .origin = first - (current != 0)};
    bool added = false;
    uint32_t count = plan->reachable_count ? plan->reachable_count : plan->nodes;
    for(uint32_t j = 0; j < count; j++) {
        uint32_t i = plan->reachable_count ? plan->reachable_nodes[j] : j;
        Instruction *node = &plan->instructions[i];
        if(node->opcode != EMA && node->opcode != RSI) continue;
        size_t period = (size_t)node->number;
        const Instruction *price = &plan->instructions[node->refs[0]];
        if(period + (node->opcode == RSI) > plan->history || price->opcode != PRICE ||
           price->option != PRICE_CLOSE || price->number != 1) continue;
        request.program.nodes[0] = (uint16_t)node->refs[0];
        request.program.nodes[1] = (uint16_t)i;
        const uint64_t key[] = {UINT64_MAX, node->opcode, period, request.origin};
        node->cached_signal = lab_cache_formula(shared, key, sizeof(key), true, false, false, build_close_series, &request);
        if(node->cached_signal) {
            node->series = lab_cache_values(node->cached_signal);
            node->cached_formula = true;
            node->formula_warmup = 0;
            plan->cached_bars = market->bars;
            added = true;
        }
    }
    if(added) {
        plan->hot_count = execution_nodes(plan, true, plan->hot_nodes);
        if(plan->hot_count == plan->nodes) plan->hot_count = 0;
    }
}

size_t lab_graph_warmup(void)
{
    return active->warmup;
}

void lab_graph_reset(void)
{
    active->step = -1;
    if(active->sma_count) memset(active->sma_batches, 0, active->sma_count * sizeof(*active->sma_batches));
    active->column = active->history - 1;
    memset(active->ready, 0, sizeof(active->ready));
    memset(active->age, 0, sizeof(active->age));
    memset(active->state_a, 0, sizeof(active->state_a));
    memset(active->state_b, 0, sizeof(active->state_b));
}

static bool exit_signal(int side, int branch)
{
    for(uint32_t i = 0; i < active->actions; i++) {
        const Action *action = &active->outputs[i];
        if(action->kind == EXIT && action->side == side && (action->branch < 0 || action->branch == branch)
            && GraphValue((int)action->node, 0) == 1) return true;
    }
    return false;
}

void lab_plan_set_commission_per_side(LabPlan *plan, double rate)
{
    plan->commission_per_side = rate;
}

void lab_plan_set_drawdown_stop(LabPlan *plan, LabDrawdownStop *stop)
{
    plan->drawdown_stop = stop;
}

LabOrders lab_plan_orders(const LabPlan *plan)
{
    return (LabOrders){ .max_positions = plan->max_positions, .pending_expiry_bars = plan->pending_expiry,
        .trailing_stop_points = plan->trailing_stop, .commission_per_side = plan->commission_per_side,
        .exit_signal = plan->max_positions == 1 ? NULL : exit_signal, .drawdown_stop = plan->drawdown_stop,
        .omit_context_profit = !plan->reads_context_profit,
        .builder_execution = (plan->flags & BUILDER_EXECUTION) != 0 };
}

LabSignal lab_graph_observe(const LabBar *bars, size_t current, LabContext context)
{
    if(active->close_series_market) cache_close_smoothers(active, bars, current);
    active->bars = bars;
    active->current = current;
    active->context = context;
    active->step++;
    graph_column(active, active->column + 1 == active->history ? 0 : active->column + 1);
    const uint16_t *indices = NULL;
    uint32_t count = active->nodes;
    const bool warmed = active->step >= (int)active->warmup && current >= active->warmup;
    if((active->hot_count || active->series_count) && warmed) {
        size_t bar = (size_t)(bars - active->cached_bars) + current;
        for(uint16_t j = 0; j < active->series_count; j++) {
            const SeriesInput *input = &active->series_inputs[j];
            double value = input->series[bar];
            active->row[input->node] = isfinite(value) ? value : EMPTY_VALUE;
        }
        indices = active->hot_nodes;
        count = active->hot_count;
    } else if(active->reachable_count) {
        indices = active->reachable_nodes;
        count = active->reachable_count;
    }
    const bool block_entry = !(active->flags & SAME_BAR) && context.reentry_blocked;
#ifndef LAB_REPLAY
    if(warmed) {
        const PhaseNodes *phase = context.side == 0 ? &active->entry_phase : block_entry ? &active->exit_phase : NULL;
        if(phase && phase->shorter) {
            indices = phase->nodes;
            count = phase->count;
        }
    }
#endif
    const Instruction *instructions = active->instructions;
    double *row = active->row;
    for(uint32_t j = 0; j < count; j++) {
        uint32_t i = indices ? indices[j] : j;
        double value = evaluate(&instructions[i], (int)i);
        row[i] = GraphKnown(value) ? value : EMPTY_VALUE;
    }

    LabSignal result = { .branch = -1, .exit = context.side != 0 && exit_signal(context.side, context.entry_branch) };
    for(uint32_t i = 0; !block_entry && i < active->actions; i++) {
        const Action *action = &active->outputs[i];
        if(action->kind != ENTRY || GraphValue((int)action->node, 0) != 1) continue;
        if(result.side == 0) {
            result.side = action->side;
            result.branch = action->branch;
            result.order_type = action->order_type;
            result.order_level = action->price_node < 0 ? 0 : GraphValue(action->price_node, 0);
        } else if((active->flags & REJECT_CONFLICT) && action->side != result.side) {
            result.side = 0;
            result.branch = -1;
            break;
        }
    }
    if(active->protection >= 0) {
        double atr = GraphValue(active->protection, 0);
        if(GraphKnown(atr)) result.atr = atr;
    }
    return result;
}

int lab_plan_run_cached(LabPlan *plan, const LabBar *source, size_t count, int source_period, int strategy_period,
                        int64_t start, int64_t end, const LabRisk *risk, struct LabCachedMarket *shared,
                        unsigned optimizations, const LabCutoff *cutoff, void (*equity)(const LabEquity *),
                        void (*trade)(const LabTrade *), bool (*keep_running)(void))
{
    LabBreakoutRules rules;
    LabBreakout breakout, *fast = NULL;
    LabCachedSignal *entries = NULL, *exits = NULL;
    if((optimizations & LAB_USE_BREAKOUT) && lab_plan_breakout(plan, &rules)) {
        entries = lab_cache_indicator(shared, rules.entry_period, true);
        exits = lab_cache_indicator(shared, rules.exit_period, false);
        if(!entries || !exits) {
            lab_cache_release_indicator(entries);
            lab_cache_release_indicator(exits);
            return 2;
        }
        breakout = (LabBreakout){lab_cache_entries(entries),lab_cache_exits(exits),rules.branch,rules.same_bar_reentry};
        fast = &breakout;
    } else if(strategy_period == 60 || strategy_period == 3600) {
        if(optimizations & LAB_USE_GP_CACHE) lab_plan_cache_gp_indicators(plan, shared);
        if(optimizations & LAB_USE_VOLATILITY) lab_plan_cache_volatility(plan, shared);
        if(optimizations & LAB_USE_CLOSE_SMOOTHERS) plan->close_series_market = shared;
    }
    lab_plan_activate(plan);
    LabOrders orders = lab_plan_orders(plan);
    orders.scan_observed_hour = (optimizations & LAB_SCAN_OBSERVED_HOUR) && source_period == 60 && strategy_period == 3600;
    orders.finish_halted_score = (optimizations & LAB_FINISH_HALTED_SCORE) && source_period == 60 &&
                                 (strategy_period == 60 || orders.scan_observed_hour) && !cutoff;
    if(orders.scan_observed_hour) orders.extrema_order = lab_cache_hour_extrema_order(shared, source);
    orders.batch_observed_minutes = (optimizations & LAB_USE_GP_CACHE) != 0 || orders.scan_observed_hour;
    int status = lab_run_market_with_cutoff(source, count, source_period, strategy_period, start, end, risk,
        lab_cache_market(shared), fast, &orders, cutoff, equity, trade, keep_running);
    lab_plan_activate(NULL);
    plan->close_series_market = NULL;
    lab_plan_release_volatility(plan);
    lab_cache_release_indicator(entries);
    lab_cache_release_indicator(exits);
    return status;
}
