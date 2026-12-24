/*
 * opt_unroll.c – Several iterations of a loop at once.
 *
 *     while i < n:             while i < n - 3:
 *         work(i)                  work(i); work(i + 1); work(i + 2); work(i + 3)
 *         i += 1                   i += 4
 *                              while i < n:
 *                                  work(i)
 *                                  i += 1
 *
 * Three of four conditions go away, and the additions to i become part of the
 * addresses.  Loops that do not access memory have nothing from that: there one
 * iteration mostly has to wait for the result of the one before.  If the number
 * of iterations is known, the second loop is replaced by the iterations that are
 * left, and a loop with few iterations goes away completely.
 *
 * This works on flat code, between two rounds of SSA form: a temp has the same
 * name in all copies of the body, so a value that is needed later is there no
 * matter which copy was the last one.  The loop variable is found because the
 * first round has made it simple:
 *
 *     top:
 *         body                     may contain conditions, and "stop"
 *         next = i + step          (somewhere in the body)
 *         done = next < limit
 *         jz done, exit
 *         i = next, ...            copies for the next iteration
 *         jmp top
 *     exit:
 */

#include "axis_ssa.h"
#include "axis_opt.h"
#include <stdlib.h>
#include <string.h>

#define COPIES 4            /* iterations in one round of the new loop */

/* The size of a loop is counted in instructions that calculate something */
typedef struct {
    int max_body;           /* loops up to this size are done in rounds */
    int max_trips;          /* a loop with this many iterations goes away ... */
    int max_total;          /* ... if all of them together are not larger */
} Limits;

static const Limits limits[] = {
    [OPT_O0] = {  0,  0,  0 },
    [OPT_O1] = {  0,  0,  0 },
    [OPT_O2] = {  0,  8, 64 },
    [OPT_O3] = { 24, 16, 96 },
    [OPT_Os] = {  0,  0,  0 },
};

/* again: some loops of the function were done before.  Then only those that go
 * away: the others are what is left of loops that are done. */
static Limits get_limits(OptLevel level, bool again)
{
    Limits limit = limits[level];
    if (again) limit.max_body = 0;
    return limit;
}

typedef struct {
    int      top, test, end;    /* the label, the jump out, the jump back */
    int      compare;           /* the comparison that the jump out depends on */
    int      add;               /* next = var + step */
    IRInstr  cond;              /* "next < limit": then there is another iteration */
    IROper   var;
    int64_t  step;
    int64_t  trips;             /* number of iterations, or 0 if not known */
    bool     all;               /* write all iterations one after the other */
    int      entry;             /* new label in front of it */
} Loop;

typedef struct {
    IRFunc       *fn;
    const Limits *limit;
    const int    *defs, *uses;  /* temp → how often it is set, and read */
    int          *label_at;     /* label → its instruction */
    int          *jumps;        /* label → how many jumps go there */
    int          *moved_to;     /* label → where jumps to it go now */
    int           next_label;
    IRInstr      *out;
    int           count, cap;
} Unroll;

/* ═════════════════════════════════════════════════════════════
 * Which loops
 * ═════════════════════════════════════════════════════════════ */

static bool is_jump(IROpcode op)
{
    return op == IR_JMP || op == IR_JZ || op == IR_JNZ;
}

/* Calls take so long that the condition of the loop does not matter */
static bool is_slow(IROpcode op)
{
    return op == IR_CALL || op == IR_READ || op == IR_WRITE ||
           op == IR_STR_CONCAT || op == IR_STR_EQ;
}

static bool is_work(IROpcode op)
{
    return op != IR_LABEL && op != IR_MOV && op != IR_LOAD_IMM && op != IR_NOP &&
           op != IR_JMP;
}

/* The only instruction between start and end that sets the temp, or NULL */
static const IRInstr *find_def(const Unroll *u, int temp, int start, int end)
{
    const IRInstr *def = NULL;
    for (int i = start; i < end; i++) {
        const IRInstr *ins = &u->fn->instrs[i];
        if (ins->dest.kind != OPER_TEMP || ins->dest.temp_id != temp) continue;
        if (def) return NULL;
        def = ins;
    }
    return def;
}

static bool is_set(const Unroll *u, const IROper *op, int start, int end)
{
    for (int i = start; i < end && op->kind == OPER_TEMP; i++) {
        const IRInstr *ins = &u->fn->instrs[i];
        if (ins->dest.kind == OPER_TEMP && ins->dest.temp_id == op->temp_id) return true;
    }
    return false;
}

/* The size of the loop, or -1 if it contains another one or something slow, or
 * if there are ways into it that do not start at the top */
static int measure(const Unroll *u, int top, int end, int most)
{
    const IRInstr *code = u->fn->instrs;
    int size = 0, jumps = 0;
    for (int i = top + 1; i < end; i++) {
        if (is_slow(code[i].op)) return -1;
        if (code[i].op == IR_LABEL) jumps -= u->jumps[code[i].dest.label_id];
        if (is_jump(code[i].op)) {
            int to = u->label_at[code[i].dest.label_id];
            if (to >= top && to <= i) return -1;
            if (to > i && to < end) jumps++;
        }
        size += is_work(code[i].op);
        if (size > most) return -1;
    }
    return jumps == 0 ? size : -1;
}

/* The value of the variable before the loop, if it is a constant */
static bool find_start(const Unroll *u, const Loop *l, int64_t *start)
{
    const IRInstr *code = u->fn->instrs;
    if (u->jumps[code[l->top].dest.label_id] != 1) return false;
    for (int i = l->top - 1; i >= 0; i--) {
        if (code[i].op == IR_LABEL || ir_ends_block(code[i].op)) return false;
        if (code[i].dest.kind != OPER_TEMP || code[i].dest.temp_id != l->var.temp_id)
            continue;
        *start = code[i].src1.imm;
        return code[i].op == IR_LOAD_IMM;
    }
    return false;
}

/* The numbers that a variable of the loop may reach.  Unsigned ones only as far
 * as they are the same as signed ones. */
static bool is_valid(const IRInstr *cond, int64_t v)
{
    if (cond->extra && v < 0) return false;
    return cond->src1.size == 8 ? v > -((int64_t)1 << 40) && v < (int64_t)1 << 40
                                : v == (int32_t)v;
}

/* Does the condition stop a loop with this step at some point? */
static bool is_counted(const IRInstr *cond, int64_t step)
{
    if (step == 0 || step > 1 << 20 || step < -(1 << 20)) return false;
    return step > 0 ? cond->op == IR_CMP_LT || cond->op == IR_CMP_LE
                    : cond->op == IR_CMP_GT || cond->op == IR_CMP_GE;
}

/* The number of iterations if everything is constant, 0 if it is not known */
static int64_t count_trips(const IRInstr *cond, int64_t start, int64_t step)
{
    int64_t limit = cond->src2.imm;
    if (!is_valid(cond, start) || !is_valid(cond, limit)) return 0;

    /* The first iteration always runs, then the condition decides */
    int64_t size = step > 0 ? step : -step;
    int64_t left = step > 0 ? limit - (start + step) : start + step - limit;
    if (cond->op == IR_CMP_LE || cond->op == IR_CMP_GE) left++;
    int64_t trips = left <= 0 ? 1 : 1 + (left + size - 1) / size;
    return is_valid(cond, start + trips * step) ? trips : 0;
}

/* Describe the loop that ends with the jump at 'end' */
static bool find_loop(const Unroll *u, int end, Loop *l)
{
    const IRInstr *code = u->fn->instrs;
    l->end = end;
    l->top = u->label_at[code[end].dest.label_id];

    /* Only copies between the condition and the jump */
    int test = end - 1;
    while (test > l->top && (code[test].op == IR_MOV || code[test].op == IR_LOAD_IMM)) test--;
    const IRInstr *jump = &code[test];
    if (test <= l->top || (jump->op != IR_JZ && jump->op != IR_JNZ) ||
        jump->src1.kind != OPER_TEMP || u->defs[jump->src1.temp_id] != 1 ||
        u->uses[jump->src1.temp_id] != 1)
        return false;
    l->test = test;

    const IRInstr *cond = find_def(u, jump->src1.temp_id, l->top, test);
    if (!cond || !ir_is_cmp(cond->op)) return false;
    l->compare = (int)(cond - code);
    l->cond    = *cond;
    if (jump->op == IR_JNZ) l->cond.op = ir_cmp_opposite(l->cond.op);
    if (l->cond.src1.kind != OPER_TEMP || u->defs[l->cond.src1.temp_id] != 1 ||
        !is_set(u, &l->cond.src1, l->top, end)) {
        IROper t = l->cond.src1; l->cond.src1 = l->cond.src2; l->cond.src2 = t;
        l->cond.op = ir_cmp_mirrored(l->cond.op);
    }
    IROper next = l->cond.src1;
    if (next.kind != OPER_TEMP || u->defs[next.temp_id] != 1 ||
        (next.size != 4 && next.size != 8) || l->cond.src2.size != next.size ||
        is_set(u, &l->cond.src2, l->top, end))
        return false;

    const IRInstr *add = find_def(u, next.temp_id, l->top, test);
    if (!add || add->op != IR_ADD || add->src1.kind != OPER_TEMP ||
        add->src1.size != next.size || add->dest.size != next.size ||
        add->src2.kind != OPER_IMM)
        return false;
    l->add  = (int)(add - code);
    l->var  = add->src1;
    l->step = add->src2.imm;
    const IRInstr *copy = find_def(u, l->var.temp_id, l->top, end);
    if (!copy || copy < jump || copy->op != IR_MOV || copy->src1.kind != OPER_TEMP ||
        copy->src1.temp_id != next.temp_id)
        return false;

    int64_t start;
    if (!is_counted(&l->cond, l->step)) return false;
    l->trips = l->cond.src2.kind == OPER_IMM && find_start(u, l, &start)
             ? count_trips(&l->cond, start, l->step) : 0;
    return true;
}

/* The limit for a round: if the variable is below that, there are COPIES
 * iterations.  Only for a constant. */
static int64_t round_limit(const Loop *l)
{
    return l->cond.src2.imm - (COPIES - 1) * l->step;
}

/* Can the loop go away completely? */
static bool wants_all(const Unroll *u, const Loop *l, int size)
{
    return l->trips > 0 && l->trips <= u->limit->max_trips &&
           l->trips * size <= u->limit->max_total;
}

static bool wants_rounds(const Unroll *u, const Loop *l, int size)
{
    if (size > u->limit->max_body || (l->trips > 0 && l->trips < COPIES)) return false;
    bool has_access = false;
    for (int i = l->top; i < l->test && !has_access; i++)
        has_access = u->fn->instrs[i].op == IR_INDEX_LOAD ||
                     u->fn->instrs[i].op == IR_INDEX_STORE;
    if (!has_access) return false;
    if (l->cond.src2.kind == OPER_IMM)
        return is_valid(&l->cond, l->cond.src2.imm) && is_valid(&l->cond, round_limit(l));
    return l->step > 0 || !l->cond.extra;
}

/* ═════════════════════════════════════════════════════════════
 * The new code
 * ═════════════════════════════════════════════════════════════ */

static void add(Unroll *u, IRInstr ins)
{
    if (u->count == u->cap) {
        u->cap = u->cap * 2 + 64;
        u->out = (IRInstr *)xrealloc(u->out, (size_t)u->cap * sizeof(IRInstr));
    }
    u->out[u->count++] = ins;
}

/* A copy of old instructions */
static void add_range(Unroll *u, int start, int end)
{
    for (int i = start; i < end; i++) {
        IRInstr ins = u->fn->instrs[i];
        if (is_jump(ins.op) || ins.op == IR_LABEL)
            ins.dest.label_id = u->moved_to[ins.dest.label_id];
        add(u, ins);
    }
}

/* A label or a plain jump */
static void add_label(Unroll *u, const Loop *l, IROpcode op, int label)
{
    add(u, (IRInstr){ .op = op, .loc = l->cond.loc,
                      .dest = { .kind = OPER_LABEL, .label_id = label } });
}

/* Jump to the label if x op y is false */
static void add_test(Unroll *u, const Loop *l, IROpcode op, IROper x, IROper y, int label)
{
    IROper result = { .kind = OPER_TEMP, .size = l->cond.dest.size,
                      .temp_id = u->fn->temp_count++ };
    add(u, (IRInstr){ .op = op, .dest = result, .src1 = x, .src2 = y,
                      .extra = l->cond.extra, .loc = l->cond.loc });
    add(u, (IRInstr){ .op = IR_JZ, .src1 = result, .loc = l->cond.loc,
                      .dest = { .kind = OPER_LABEL, .label_id = label } });
}

/* The body once more, with labels of its own, but without the comparison.
 * first: the variable at the beginning of 'done' iterations before this one. */
static void add_body(Unroll *u, const Loop *l, IROper first, int done)
{
    const IRInstr *code = u->fn->instrs;
    for (int i = l->top + 1; i < l->test; i++)
        if (code[i].op == IR_LABEL) u->moved_to[code[i].dest.label_id] = u->next_label++;
    for (int i = l->top + 1; i < l->test; i++) {
        if (i == l->compare) continue;
        add_range(u, i, i + 1);
        if (i == l->add) {
            IRInstr *next = &u->out[u->count - 1];
            next->src1     = first;
            next->src2.imm = (done + 1) * l->step;
        }
    }
    for (int i = l->top + 1; i < l->test; i++)
        if (code[i].op == IR_LABEL)
            u->moved_to[code[i].dest.label_id] = code[i].dest.label_id;
}

/* A number of iterations without a condition.  At the end of the last one the
 * variables still have the old values. */
static void add_iterations(Unroll *u, const Loop *l, int count)
{
    IROper first = l->var;
    first.temp_id = u->fn->temp_count++;
    if (count > 0)
        add(u, (IRInstr){ .op = IR_MOV, .dest = first, .src1 = l->var, .loc = l->cond.loc });
    for (int k = 0; k < count; k++) {
        if (k > 0) add_range(u, l->test + 1, l->end);
        add_body(u, l, first, k);
    }
}

/* Jumps to 'other' if there are not enough iterations for a round.  Returns the
 * limit for the variable. */
static IROper add_guard(Unroll *u, const Loop *l, int other)
{
    IROper limit = l->cond.src2;
    if (limit.kind == OPER_IMM) {
        limit.imm = round_limit(l);
    } else {
        /* limit - 3 * step must not wrap around */
        int64_t rest = (COPIES - 1) * l->step;
        int64_t low  = l->cond.extra ? 0 : limit.size == 8 ? INT64_MIN : INT32_MIN;
        int64_t high = limit.size == 8 ? INT64_MAX : INT32_MAX;
        IROper  edge = { .kind = OPER_IMM, .size = limit.size,
                         .imm  = l->step > 0 ? low + rest : high + rest };
        IROper  dist = { .kind = OPER_IMM, .size = limit.size, .imm = rest };
        add_test(u, l, l->step > 0 ? IR_CMP_GE : IR_CMP_LE, limit, edge, other);
        IRInstr sub = { .op = IR_SUB, .dest = limit, .src1 = limit, .src2 = dist,
                        .loc = l->cond.loc };
        sub.dest.temp_id = u->fn->temp_count++;
        add(u, sub);
        limit = sub.dest;
    }
    if (l->trips == 0) add_test(u, l, l->cond.op, l->var, limit, other);
    return limit;
}

static void add_loop(Unroll *u, const Loop *l)
{
    int top  = u->fn->instrs[l->top].dest.label_id;
    int exit = u->fn->instrs[l->test].dest.label_id;
    add_label(u, l, IR_LABEL, l->entry);
    if (l->all) {
        add_iterations(u, l, (int)l->trips);
        add_label(u, l, IR_JMP, u->moved_to[exit]);
        return;
    }

    int    round = u->next_label++, rest = u->next_label++;
    IROper limit = add_guard(u, l, top);
    add_label(u, l, IR_LABEL, round);
    add_iterations(u, l, COPIES);
    add_test(u, l, l->cond.op, l->cond.src1, limit, rest);
    add_range(u, l->test + 1, l->end);
    add_label(u, l, IR_JMP, round);
    add_label(u, l, IR_LABEL, rest);

    int left = (int)(l->trips % COPIES);
    if (l->trips == 0) {
        /* The old loop, if there is another iteration */
        add_range(u, l->compare, l->compare + 1);
        add_range(u, l->test, l->end);
        add_label(u, l, IR_LABEL, top);
        add_range(u, l->top + 1, l->end);
        add_label(u, l, IR_JMP, top);
    } else {
        if (left > 0) add_range(u, l->test + 1, l->end);
        add_iterations(u, l, left);
        add_label(u, l, IR_JMP, u->moved_to[exit]);
    }
}

static Loop *find_loops(Unroll *u, int *count)
{
    const IRInstr *code = u->fn->instrs;
    Loop *loops = NULL;
    int   most  = AXIS_MAX(u->limit->max_body, u->limit->max_total);
    for (int i = 0; i < u->fn->instr_count; i++) {
        if (code[i].op != IR_JMP || u->label_at[code[i].dest.label_id] >= i) continue;
        Loop l;
        int  size = measure(u, u->label_at[code[i].dest.label_id], i, most);
        if (size < 0 || !find_loop(u, i, &l)) continue;
        l.all = wants_all(u, &l, size);
        if (!l.all && !wants_rounds(u, &l, size)) continue;

        l.entry = u->next_label++;
        u->moved_to[code[i].dest.label_id] = l.entry;
        if (*count % 16 == 0)
            loops = (Loop *)xrealloc(loops, ((size_t)*count + 16) * sizeof(Loop));
        loops[(*count)++] = l;
    }
    return loops;
}

bool opt_unroll_loops(IRFunc *fn, OptLevel level, bool again)
{
    int    labels = func_max_label(fn) + 1, count = 0;
    int   *defs   = opt_count_defs(fn), *uses = opt_count_uses(fn);
    Limits limit  = get_limits(level, again);
    Unroll u = { .fn = fn, .limit = &limit, .next_label = labels,
                 .defs = defs, .uses = uses };
    u.label_at = (int *)xmalloc(((size_t)labels + 1) * sizeof(int));
    u.moved_to = (int *)xmalloc(((size_t)labels + 1) * sizeof(int));
    u.jumps    = (int *)xcalloc((size_t)labels + 1, sizeof(int));
    for (int i = 0; i < labels; i++) u.moved_to[i] = i;
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_LABEL) u.label_at[ins->dest.label_id] = i;
        else if (is_jump(ins->op)) u.jumps[ins->dest.label_id]++;
    }

    Loop *loops = find_loops(&u, &count);
    int   at    = 0;
    for (int k = 0; k < count; k++) {
        add_range(&u, at, loops[k].top);
        add_loop(&u, &loops[k]);
        at = loops[k].end + 1;
    }
    if (count > 0) {
        add_range(&u, at, fn->instr_count);
        fn->instrs      = u.out;
        fn->instr_count = u.count;
        fn->instr_cap   = u.cap;
    }
    free(loops);
    free(defs);
    free(uses);
    free(u.label_at);
    free(u.moved_to);
    free(u.jumps);
    return count > 0;
}

/* ═════════════════════════════════════════════════════════════
 * Is there a loop at all?
 * ═════════════════════════════════════════════════════════════ */

/* Does the loop from header to latch look like one from above? */
static bool looks_right(const SSAFunc *sf, const IRInstr **def, int header, int latch,
                        const Limits *limit)
{
    const SSABlock *blk = &sf->blocks[latch];
    if (blk->instr_end <= blk->instr_start) return false;
    const IRInstr *jump = &sf->ir_func->instrs[blk->instr_end - 1];
    if ((jump->op != IR_JZ && jump->op != IR_JNZ) || jump->src1.kind != OPER_TEMP ||
        !def[jump->src1.temp_id] || !ir_is_cmp(def[jump->src1.temp_id]->op))
        return false;

    IRInstr cond = *def[jump->src1.temp_id];
    if ((jump->op == IR_JNZ) != (blk->succs[0] == header)) cond.op = ir_cmp_opposite(cond.op);
    for (int p = 0; p < sf->blocks[header].phi_count; p++) {
        const SSAPhi *phi = &sf->blocks[header].phis[p];
        if (phi->eliminated || phi->arg_count != 2) continue;
        int back = phi->arg_blocks[0] == latch ? 0 : 1;
        int next = phi->args[back], start = phi->args[1 - back];
        if (next < 0 || start < 0 || !def[next] || def[next]->op != IR_ADD ||
            def[next]->src2.kind != OPER_IMM)
            continue;
        if (cond.src2.kind == OPER_TEMP && cond.src2.temp_id == next) {
            IROper t = cond.src1; cond.src1 = cond.src2; cond.src2 = t;
            cond.op = ir_cmp_mirrored(cond.op);
        }
        if (cond.src1.kind != OPER_TEMP || cond.src1.temp_id != next) continue;
        int64_t step = def[next]->src2.imm;
        if (!is_counted(&cond, step)) return false;
        if (limit->max_body > 0) return true;
        if (cond.src2.kind != OPER_IMM || !def[start] || def[start]->op != IR_LOAD_IMM)
            return false;
        int64_t trips = count_trips(&cond, def[start]->src1.imm, step);
        return trips > 0 && trips <= limit->max_trips;
    }
    return false;
}

bool ssa_can_unroll(SSAFunc *sf, OptLevel level, bool again)
{
    Limits limit = get_limits(level, again);
    if (limit.max_total == 0) return false;

    const IRInstr **def = NULL;
    bool found = false;
    for (int b = 0; b < sf->block_count && !found; b++) {
        for (int e = 0; e < sf->blocks[b].succ_count && !found; e++) {
            int header = sf->blocks[b].succs[e];
            if (sf->blocks[b].succ_count != 2 || !ssa_dominates(sf, header, b)) continue;
            if (!def) {
                def = (const IRInstr **)xcalloc((size_t)sf->ssa_temp_count + 1, sizeof *def);
                for (int i = 0; i < sf->ir_func->instr_count; i++) {
                    const IRInstr *ins = &sf->ir_func->instrs[i];
                    if (ins->dest.kind == OPER_TEMP && !ir_reads_dest(ins->op))
                        def[ins->dest.temp_id] = ins;
                }
            }
            found = looks_right(sf, def, header, b, &limit);
        }
    }
    free(def);
    return found;
}
