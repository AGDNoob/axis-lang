#include "axis_opt.h"
#include "axis_ssa.h"
#include <string.h>
#include <stdlib.h>

/* ═════════════════════════════════════════════════════════════
 * Function Inlining
 *
 * Puts the body of a function in the place of its calls, and
 * drops the functions that nobody calls any more.
 *
 * It works from the bottom of the call graph upwards: when a
 * function is looked at, the functions that it calls are finished.
 * So every call of the source is decided on once, and every
 * function is written once, into an array of the right size.  The
 * time is linear in the size of the result, which InlineLimits
 * keeps within bounds.
 * ═════════════════════════════════════════════════════════════ */

/* Costs are in instructions of the CPU, very roughly (see cost_of) */
typedef struct {
    int small;          /* inline a function up to this cost everywhere */
    int once;           /* the same if there is only one call of it */
    int growth;         /* percent that the program may grow */
    int caller;         /* IR instructions a function may reach by inlining */
    int recursion;      /* how often a function is inlined into itself */
} InlineLimits;

static const InlineLimits inline_limits[] = {
    /*             small  once  growth  caller  recursion */
    [OPT_O0] = {       0,    0,      0,      0,  0 },
    [OPT_O1] = {      16,  150,     50,   2000,  0 },
    [OPT_O2] = {      40,  300,    100,   3000,  2 },
    [OPT_O3] = {      80,  600,    300,   5000,  2 },
    [OPT_Os] = {       0,  300,      0,   3000,  0 },
};

/* A call and the code around it that saves registers take about this much, and
 * one more for each argument */
#define COST_CALL 6

/* Bytes of variables that inlining may add to the frame of a function.  In a
 * recursive function they count for every level. */
#define MAX_FRAME           4096
#define MAX_FRAME_RECURSIVE 128

/* Two calls of one function are never active at the same time, so they can
 * share its variables.  But a variable only becomes a temp if all accesses use
 * it in the same way, so calls of functions with few variables get their own.
 * opt_shrink_frame removes those that are not needed in the end. */
#define MAX_OWN_FRAME       256

typedef struct {
    IRFunc *fn;
    int     first_call;     /* its calls in Inliner.callees */
    int     call_count;
    int     callers;        /* how many calls of it there are */
    int     cost;
    int     labels;         /* its labels are 0 .. labels - 1 */
    int     returns;
    bool    in_cycle;       /* can it call itself, maybe through others? */
    int     frame_user;     /* the last function that got its frame, ... */
    int     frame_shift;    /* ... and where it is in there */
} Node;

typedef struct {
    IRProgram          *ir;
    const InlineLimits *limits;
    Node               *nodes;      /* in the order of ir->funcs */
    int                 count;
    int                *by_name;    /* hash table of nodes, -1: empty */
    int                 name_cap;   /* a power of 2 */
    int                *callees;    /* the called nodes, call by call */
    int                *order;      /* nodes, callees before callers */
    int                 budget;     /* cost that may still be added */
} Inliner;

/* ── Shared helpers ───────────────────────────────────────── */

int func_max_label(const IRFunc *fn)
{
    int mx = -1;
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->dest.kind == OPER_LABEL && ins->dest.label_id > mx)
            mx = ins->dest.label_id;
        if (ins->src1.kind == OPER_LABEL && ins->src1.label_id > mx)
            mx = ins->src1.label_id;
    }
    return mx;
}

/* ── Call graph ───────────────────────────────────────────── */

static uint32_t hash_name(const char *s)
{
    uint32_t h = 2166136261u;       /* FNV-1a */
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

/* The place of a name in the hash table, or where it belongs */
static int *find_name(const Inliner *in, const char *name)
{
    uint32_t mask = (uint32_t)in->name_cap - 1;
    uint32_t i = hash_name(name) & mask;
    while (in->by_name[i] >= 0) {
        const char *other = in->nodes[in->by_name[i]].fn->name;
        if (other == name || strcmp(other, name) == 0) break;
        i = (i + 1) & mask;
    }
    return &in->by_name[i];
}

/* The labels of the whole program are numbered in a row.  Numbers of its own
 * keep the tables small that passes make for the labels of a function. */
static void renumber_labels(Node *node, int *number)
{
    IRFunc *fn = node->fn;
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op == IR_LABEL)
            number[fn->instrs[i].dest.label_id] = node->labels++;
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].dest.kind == OPER_LABEL)
            fn->instrs[i].dest.label_id = number[fn->instrs[i].dest.label_id];
}

static int cost_of(const IRInstr *ins)
{
    switch (ins->op) {
    case IR_NOP: case IR_LABEL: case IR_LOAD_IMM: case IR_LOAD_VAR:
    case IR_JMP: case IR_ARG: case IR_RET: case IR_RET_VOID:
        return 0;               /* mostly operands, or gone after inlining */
    default:
        return ir_is_call(ins->op) ? 4 : 1;
    }
}

static void measure(Node *node)
{
    node->cost = node->returns = 0;
    for (int i = 0; i < node->fn->instr_count; i++) {
        const IRInstr *ins = &node->fn->instrs[i];
        node->cost += cost_of(ins);
        if (ins->op == IR_RET || ins->op == IR_RET_VOID) node->returns++;
    }
}

static void build_call_graph(Inliner *in)
{
    IRProgram *ir = in->ir;
    in->count = ir->func_count;
    in->nodes = (Node *)xcalloc((size_t)in->count + 1, sizeof(Node));

    in->name_cap = 16;
    while (in->name_cap < in->count * 2) in->name_cap *= 2;
    in->by_name = (int *)xmalloc((size_t)in->name_cap * sizeof(int));
    for (int i = 0; i < in->name_cap; i++) in->by_name[i] = -1;

    int calls = 0, max_label = 0;
    for (int f = 0; f < in->count; f++) {
        IRFunc *fn = &ir->funcs[f];
        in->nodes[f].fn = fn;
        in->nodes[f].frame_user = -1;
        *find_name(in, fn->name) = f;
        max_label = AXIS_MAX(max_label, func_max_label(fn));
        for (int i = 0; i < fn->instr_count; i++)
            if (fn->instrs[i].op == IR_CALL) calls++;
    }

    int *number = (int *)xmalloc(((size_t)max_label + 1) * sizeof(int));
    in->callees = (int *)xmalloc(((size_t)calls + 1) * sizeof(int));
    calls = 0;
    for (int f = 0; f < in->count; f++) {
        Node *node = &in->nodes[f];
        node->first_call = calls;
        for (int i = 0; i < node->fn->instr_count; i++)
            if (node->fn->instrs[i].op == IR_CALL)
                in->callees[calls++] = *find_name(in, node->fn->instrs[i].src1.func_name);
        node->call_count = calls - node->first_call;
        renumber_labels(node, number);
        measure(node);
    }
    free(number);
}

/* Fill in->order (Tarjan's algorithm for strongly connected components, with
 * a stack of its own: a chain of calls can be long).  Only what main needs
 * gets into it.  Counts the calls and finds out who is recursive as well. */
static void sort_call_graph(Inliner *in, int main_node)
{
    enum { NEW = 0, DONE = INT32_MAX };
    typedef struct { int node, call; } Visit;

    size_t n = (size_t)in->count;
    int   *seen  = (int *)xcalloc(n, sizeof(int));  /* when it was found */
    int   *low   = (int *)xmalloc(n * sizeof(int)); /* the earliest one it reaches */
    int   *open  = (int *)xmalloc(n * sizeof(int)); /* in an unfinished component */
    Visit *path  = (Visit *)xmalloc(n * sizeof(Visit));
    int    opened = 0, depth = 0, found = 0, sorted = 0;

    in->order = (int *)xmalloc(n * sizeof(int));
    path[depth++] = (Visit){ main_node, 0 };
    seen[main_node] = low[main_node] = ++found;
    open[opened++] = main_node;

    while (depth > 0) {
        Visit *v    = &path[depth - 1];
        Node  *node = &in->nodes[v->node];
        if (v->call < node->call_count) {
            int callee = in->callees[node->first_call + v->call++];
            if (callee < 0) continue;
            in->nodes[callee].callers++;
            if (callee == v->node) node->in_cycle = true;
            if (seen[callee] == NEW) {
                seen[callee] = low[callee] = ++found;
                open[opened++] = callee;
                path[depth++] = (Visit){ callee, 0 };
            } else if (seen[callee] != DONE) {
                low[v->node] = AXIS_MIN(low[v->node], seen[callee]);
            }
            continue;
        }

        int f = v->node;
        depth--;
        if (depth > 0) {
            int caller = path[depth - 1].node;
            low[caller] = AXIS_MIN(low[caller], low[f]);
        }
        if (low[f] != seen[f]) continue;        /* somebody below it calls back */
        bool alone = open[opened - 1] == f;
        int  member;
        do {
            member = open[--opened];
            if (!alone) in->nodes[member].in_cycle = true;
            seen[member] = DONE;
            in->order[sorted++] = member;
        } while (member != f);
    }

    in->count = sorted;
    free(seen);
    free(low);
    free(open);
    free(path);
}

/* ── Writing the new body ─────────────────────────────────── */

typedef struct {
    IRInstr *instrs;
    int      count;
    int      temps, labels;     /* how many of them it has */
} Body;

static void add(Body *body, IRInstr ins)
{
    body->instrs[body->count++] = ins;
}

/* For every call: how far down the variables of the callee are placed, or ... */
enum { NOT_INLINED = -1 };

/* What has to be added to the numbers in an inlined body */
typedef struct { int temp, label, stack; } Shift;

static IROper shifted(IROper op, const Shift *by)
{
    switch (op.kind) {
    case OPER_TEMP:  op.temp_id   += by->temp;  break;
    case OPER_LABEL: op.label_id  += by->label; break;
    case OPER_STACK: op.stack_off += by->stack; break;
    default: break;
    }
    return op;
}

/* The parameters of the callee get their values */
static void add_params(Body *body, const IRFunc *callee, const IROper *args,
                       const Shift *by, SrcLoc loc)
{
    for (int p = 0; p < callee->param_count; p++) {
        const IRParamInfo *info = &callee->param_info[p];
        IROper slot = { .kind = OPER_STACK, .size = info->size,
                        .stack_off = info->offset + by->stack };
        add(body, (IRInstr){ .op = IR_STORE_VAR, .dest = slot, .src1 = args[p],
                             .loc = loc });
    }
}

/* Add the callee in the place of a call.  Its IR_ARGs are the last
 * instructions of body. */
static void add_callee(Body *body, const Node *callee, int frame_shift,
                       const IRInstr *call)
{
    const IRFunc *fn = callee->fn;
    int n = fn->param_count;
    IROper *args = (IROper *)xmalloc(((size_t)n + 1) * sizeof(IROper));
    body->count -= n;
    for (int a = 0; a < n; a++) {
        const IRInstr *arg = &body->instrs[body->count + a];
        args[arg->dest.imm] = arg->src1;
    }

    Shift by = { body->temps, body->labels, -frame_shift };
    body->temps  += fn->temp_count;
    body->labels += callee->labels;
    IROper end = { .kind = OPER_LABEL, .label_id = body->labels++ };
    bool   end_used = false;

    add_params(body, fn, args, &by, call->loc);
    free(args);

    for (int i = 0; i < fn->instr_count; i++) {
        IRInstr ins = fn->instrs[i];
        ins.dest = shifted(ins.dest, &by);
        ins.src1 = shifted(ins.src1, &by);
        ins.src2 = shifted(ins.src2, &by);
        if (ins.op != IR_RET && ins.op != IR_RET_VOID) {
            add(body, ins);
            continue;
        }
        if (ins.op == IR_RET && call->dest.kind == OPER_TEMP)
            add(body, (IRInstr){ .op = ins.src1.kind == OPER_IMM ? IR_LOAD_IMM : IR_MOV,
                                 .dest = call->dest, .src1 = ins.src1, .loc = ins.loc });
        if (i < fn->instr_count - 1) {
            add(body, (IRInstr){ .op = IR_JMP, .dest = end, .loc = ins.loc });
            end_used = true;
        }
    }
    if (end_used)
        add(body, (IRInstr){ .op = IR_LABEL, .dest = end, .loc = call->loc });
}

/* An upper limit for what add_callee adds */
static int added_instrs(const Node *callee)
{
    return callee->fn->instr_count + callee->returns + 2 * callee->fn->param_count + 1;
}

/* ── Decisions ────────────────────────────────────────────── */

/* The back-end expects the IR_ARGs directly before their call; without them
 * the call cannot be replaced. */
static bool has_its_args(const IRFunc *fn, int call, const IRFunc *callee)
{
    int n = callee->param_count;
    if (fn->instrs[call].src2.imm != n || call < n) return false;
    for (int a = call - n; a < call; a++)
        if (fn->instrs[a].op != IR_ARG || fn->instrs[a].dest.imm != a - (call - n))
            return false;
    return true;
}

static bool calls_itself(const Inliner *in, const Node *node)
{
    for (int c = 0; c < node->call_count; c++)
        if (in->callees[node->first_call + c] == (int)(node - in->nodes)) return true;
    return false;
}

/* Is it good to have the callee in the caller, which has 'size' instructions
 * and 'frame' bytes of variables so far? */
static bool frame_fits(const Node *caller, const Node *callee, int frame)
{
    int allowed = caller->in_cycle ? MAX_FRAME_RECURSIVE : MAX_FRAME;
    return frame + callee->fn->stack_size <= caller->fn->stack_size + allowed;
}

/* Is the program smaller afterwards?  The function itself is gone then. */
static bool saves_code(const Node *callee)
{
    int64_t call = COST_CALL + callee->fn->param_count;
    return (int64_t)callee->cost * (callee->callers - 1) <= call * callee->callers;
}

static bool worth_inlining(Inliner *in, const Node *caller, const Node *callee,
                           int size, int frame)
{
    const InlineLimits *max = in->limits;

    /* Its body would bring the same call back, again and again */
    if (callee == caller || callee->fn->instr_count == 0 || calls_itself(in, callee))
        return false;

    if (callee->frame_user != (int)(caller - in->nodes) &&
        !frame_fits(caller, callee, frame))
        return false;
    /* Some passes take more time per instruction in large functions.  Main
     * may be large by itself. */
    if (size + added_instrs(callee) > AXIS_MAX(max->caller, 2 * caller->fn->instr_count))
        return false;

    if (callee->callers == 1 && !callee->in_cycle) return callee->cost <= max->once;
    if (callee->cost <= COST_CALL || (!callee->in_cycle && saves_code(callee))) return true;
    if (callee->cost > max->small || callee->cost > in->budget) return false;
    in->budget -= callee->cost;
    return true;
}

/* Write the function again, with the body of the callee instead of the calls
 * that have a shift.  'size' instructions are enough. */
static void replace_calls(Inliner *in, Node *node, const int *shifts,
                          const int *callees, int size, int frame)
{
    IRFunc *fn = node->fn;
    Body body = { .temps = fn->temp_count, .labels = node->labels };
    body.instrs = (IRInstr *)arena_alloc(in->ir->arena, (size_t)size * sizeof(IRInstr));
    for (int i = 0, c = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op != IR_CALL || shifts[c++] == NOT_INLINED)
            add(&body, *ins);
        else
            add_callee(&body, &in->nodes[callees[c - 1]], shifts[c - 1], ins);
    }
    fn->instrs      = body.instrs;
    fn->instr_count = body.count;
    fn->instr_cap   = size;
    fn->temp_count  = body.temps;
    fn->stack_size  = frame;
    node->labels    = body.labels;
    measure(node);
}

/* A small function that calls itself does the work of two levels at once: only
 * every second one is a real call then.  Calls in a tail position are left,
 * they become a jump. */
static void unroll_recursion(Inliner *in, int f)
{
    Node   *node = &in->nodes[f];
    IRFunc *fn   = node->fn;
    int calls = 0, inlined = 0;
    for (int i = 0; i < fn->instr_count; i++) calls += fn->instrs[i].op == IR_CALL;

    int *shifts  = (int *)xmalloc(((size_t)calls + 1) * sizeof(int));
    int *callees = (int *)xmalloc(((size_t)calls + 1) * sizeof(int));
    int  own = AXIS_ALIGN(fn->stack_size, 16), frame = own;
    for (int i = 0, c = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op != IR_CALL) continue;
        callees[c]  = *find_name(in, ins->src1.func_name);
        shifts[c++] = NOT_INLINED;
        if (callees[c - 1] != f || !has_its_args(fn, i, fn)) continue;
        const IRInstr *next = ins + 1;
        if (i + 1 < fn->instr_count &&
            (next->op == IR_RET_VOID ||
             (next->op == IR_RET && next->src1.kind == OPER_TEMP &&
              ins->dest.kind == OPER_TEMP && next->src1.temp_id == ins->dest.temp_id)))
            continue;
        shifts[c - 1] = frame;
        frame += own;
        inlined++;
    }
    int cost = node->cost * inlined;
    if (inlined > 0 && node->cost <= in->limits->small && cost <= in->budget &&
        frame - own <= 4 * MAX_FRAME_RECURSIVE) {
        in->budget -= cost;
        IRFunc body = *fn;
        size_t bytes = (size_t)fn->object_count * sizeof(IRObject);
        body.objects = (IRObject *)xmalloc(bytes + 1);
        if (bytes > 0) memcpy(body.objects, fn->objects, bytes);
        for (int c = 0; c < calls; c++)
            if (shifts[c] != NOT_INLINED) ir_append_objects(fn, &body, shifts[c]);
        free(body.objects);
        replace_calls(in, node, shifts, callees,
                      fn->instr_count + inlined * added_instrs(node), frame);
    }
    free(shifts);
    free(callees);
}

static void inline_calls(Inliner *in, int f)
{
    Node   *node = &in->nodes[f];
    IRFunc *fn = node->fn;

    int *shifts = (int *)xmalloc(((size_t)node->call_count + 1) * sizeof(int));
    for (int c = 0; c < node->call_count; c++) shifts[c] = NOT_INLINED;

    int size = fn->instr_count, frame = AXIS_ALIGN(fn->stack_size, 16);
    bool any = false;
    for (int i = 0, c = 0; i < fn->instr_count; i++) {
        if (fn->instrs[i].op != IR_CALL) continue;
        int g = in->callees[node->first_call + c++];
        if (g < 0) continue;
        Node *callee = &in->nodes[g];
        if (!has_its_args(fn, i, callee->fn) ||
            !worth_inlining(in, node, callee, size, frame))
            continue;
        any = true;
        size += added_instrs(callee);
        if (callee->frame_user != f || (callee->fn->stack_size <= MAX_OWN_FRAME &&
                                        frame_fits(node, callee, frame))) {
            callee->frame_user  = f;
            callee->frame_shift = frame;
            ir_append_objects(fn, callee->fn, frame);
            frame += AXIS_ALIGN(callee->fn->stack_size, 16);
        }
        shifts[c - 1] = callee->frame_shift;
    }

    if (any)
        replace_calls(in, node, shifts, &in->callees[node->first_call], size, frame);
    free(shifts);
    for (int r = 0; r < in->limits->recursion; r++) unroll_recursion(in, f);
}

/* ── The pass ─────────────────────────────────────────────── */

/* Drop the functions that main does not need, directly or through others */
static void remove_unused(Inliner *in, int main_node)
{
    IRProgram *ir = in->ir;
    bool *used = (bool *)xcalloc((size_t)ir->func_count, sizeof(bool));
    int  *todo = (int *)xmalloc((size_t)ir->func_count * sizeof(int));
    int   count = 0;

    todo[count++] = main_node;
    used[main_node] = true;
    while (count > 0) {
        const IRFunc *fn = &ir->funcs[todo[--count]];
        for (int i = 0; i < fn->instr_count; i++) {
            if (fn->instrs[i].op != IR_CALL) continue;
            int callee = *find_name(in, fn->instrs[i].src1.func_name);
            if (callee < 0 || used[callee]) continue;
            used[callee] = true;
            todo[count++] = callee;
        }
    }

    int w = 0;
    for (int f = 0; f < ir->func_count; f++)
        if (used[f]) ir->funcs[w++] = ir->funcs[f];
    ir->func_count = w;
    free(used);
    free(todo);
}

void opt_inline(IRProgram *ir, OptLevel level)
{
    Inliner in = { .ir = ir, .limits = &inline_limits[level] };
    build_call_graph(&in);
    int main_node = *find_name(&in, "main");

    if (main_node >= 0) {
        sort_call_graph(&in, main_node);

        int64_t cost = 0;
        for (int i = 0; i < in.count; i++) cost += in.nodes[in.order[i]].cost;
        /* A small program may grow in any case */
        in.budget = (int)AXIS_MIN((cost + 1000) * in.limits->growth / 100, 1000000000);

        for (int i = 0; i < in.count; i++) inline_calls(&in, in.order[i]);
        remove_unused(&in, main_node);
    }

    free(in.nodes);
    free(in.by_name);
    free(in.callees);
    free(in.order);
}
