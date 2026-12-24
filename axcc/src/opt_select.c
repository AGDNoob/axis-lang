/*
 * opt_select.c – Choose between two values without a jump.
 *
 *     when a > m:                  cmp  a, m
 *         m = a                    cmovg m, a
 *
 * A jump costs a lot when the CPU guesses its direction wrong.  So if the two
 * ways after a condition only set one or two temps, both values are calculated
 * and IR_CMOV takes the right one.  That is how minimum, maximum, absolute
 * value and clamping end up without jumps.
 */

#include "axis_opt.h"
#include <string.h>
#include <stdlib.h>

/* What the two ways may contain together */
#define MAX_SETS  2         /* temps that get a value */
#define MAX_CALCS 2         /* cheap calculations before */

typedef struct {
    IROper dest;
    IROper value;           /* in terms of the temps before the condition */
} Set;

typedef struct {
    Set     sets[MAX_SETS];
    int     set_count;
    IRInstr calcs[MAX_CALCS];
    int     calc_count;
    int     end;            /* the first instruction after it */
} Way;

typedef struct {
    IRFunc *fn;
    int    *uses, *defs;
    int    *refs;           /* label → jumps to it */
    int    *copied_to;      /* temp → a temp that gets its value, or -1 */
    int     next_temp;      /* the first number that is free */
} Selects;

static bool is_temp(const IROper *op, int t)
{
    return op->kind == OPER_TEMP && op->temp_id == t;
}

static bool same_value(const IROper *a, const IROper *b)
{
    if (a->kind == OPER_IMM) return b->kind == OPER_IMM && a->imm == b->imm;
    return a->kind == OPER_TEMP && is_temp(b, a->temp_id);
}

static bool is_compare(IROpcode op)
{
    return op >= IR_CMP_EQ && op <= IR_CMP_GE;
}

static IROpcode opposite(IROpcode cmp)
{
    switch (cmp) {
    case IR_CMP_EQ: return IR_CMP_NE;
    case IR_CMP_NE: return IR_CMP_EQ;
    case IR_CMP_LT: return IR_CMP_GE;
    case IR_CMP_GE: return IR_CMP_LT;
    case IR_CMP_GT: return IR_CMP_LE;
    default:        return IR_CMP_GT;
    }
}

/* One fast instruction that cannot fail */
static bool is_cheap(const IRInstr *ins)
{
    switch (ins->op) {
    case IR_ADD: case IR_SUB: case IR_NEG: case IR_BIT_AND: case IR_BIT_OR:
    case IR_BIT_XOR: case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
        return true;
    case IR_SHL: case IR_SHR: case IR_ROL:
        return ins->src2.kind == OPER_IMM;
    default:
        return false;
    }
}

/* The value that an operand has inside of the way */
static IROper value_in(const Way *way, IROper op)
{
    for (int s = 0; op.kind == OPER_TEMP && s < way->set_count; s++)
        if (is_temp(&op, way->sets[s].dest.temp_id)) {
            IROper v = way->sets[s].value;
            v.size = op.size;
            return v;
        }
    return op;
}

/* Read the instructions from i on, up to the first one that is something else
 * than a copy or a cheap calculation */
static void read_way(Selects *sel, int i, Way *way)
{
    way->set_count = way->calc_count = 0;
    for (; i < sel->fn->instr_count; i++) {
        IRInstr ins = sel->fn->instrs[i];
        if (ins.op == IR_NOP) continue;
        if (ins.dest.kind != OPER_TEMP) break;
        ins.src1 = value_in(way, ins.src1);
        ins.src2 = value_in(way, ins.src2);

        if (ins.op == IR_MOV || ins.op == IR_LOAD_IMM) {
            if (ins.src1.kind != OPER_TEMP && ins.src1.kind != OPER_IMM) break;
            int s = 0;
            while (s < way->set_count &&
                   !is_temp(&way->sets[s].dest, ins.dest.temp_id))
                s++;
            if (s == MAX_SETS) break;
            way->sets[s] = (Set){ ins.dest, ins.src1 };
            way->set_count = AXIS_MAX(way->set_count, s + 1);
        } else {
            if (!is_cheap(&ins) || way->calc_count == MAX_CALCS) break;
            /* It will be calculated in any case, so it must not change a temp
             * that is needed otherwise */
            if (sel->defs[ins.dest.temp_id] != 1) {
                if (way->set_count == MAX_SETS) break;
                Set set = { ins.dest, ins.dest };
                set.value.temp_id = sel->next_temp + way->calc_count;
                for (int s = 0; s < way->set_count; s++)
                    if (is_temp(&way->sets[s].dest, ins.dest.temp_id)) return;
                way->sets[way->set_count++] = set;
                ins.dest = set.value;
            }
            way->calcs[way->calc_count++] = ins;
        }
    }
    way->end = i;
}

/* Is the label one of those that start at instruction i? */
static bool starts_with(const IRFunc *fn, int i, int label)
{
    for (; i < fn->instr_count; i++) {
        if (fn->instrs[i].op == IR_NOP) continue;
        if (fn->instrs[i].op != IR_LABEL) return false;
        if (fn->instrs[i].dest.label_id == label) return true;
    }
    return false;
}

/* The two ways after the jump at i, if they meet again right behind them.
 * Returns the end of the code that they are made of, or -1. */
static int read_ways(Selects *sel, int i, Way *falls, Way *jumps)
{
    const IRFunc *fn = sel->fn;
    int target = fn->instrs[i].dest.label_id;
    read_way(sel, i + 1, falls);
    jumps->set_count = jumps->calc_count = 0;
    int end = falls->end;
    if (end >= fn->instr_count) return -1;
    if (starts_with(fn, end, target)) return end;

    /* ...; jmp meet; target: ...; meet: */
    if (fn->instrs[end].op != IR_JMP) return -1;
    int meet = fn->instrs[end].dest.label_id;
    if (!starts_with(fn, end + 1, target)) return -1;
    int start = end + 1;
    for (; start < fn->instr_count; start++) {
        const IRInstr *ins = &fn->instrs[start];
        if (ins->op != IR_NOP && ins->op != IR_LABEL) break;
        if (ins->op == IR_LABEL &&
            sel->refs[ins->dest.label_id] != (ins->dest.label_id == target))
            return -1;
    }
    sel->next_temp += MAX_CALCS;
    read_way(sel, start, jumps);
    end = jumps->end;
    if (end >= fn->instr_count) return -1;
    if (fn->instrs[end].op == IR_JMP && fn->instrs[end].dest.label_id == meet) return end;
    return starts_with(fn, end, meet) ? end : -1;
}

/* dest = condition ? if_true : if_false */
typedef struct {
    IROper dest, if_true, if_false;
} Choice;

/* Instructions that it takes if one value is copied and the other one is moved
 * over it.  The copy is free if both temps can share a register. */
static int cost_of(const Selects *sel, const Choice *c, const IROper *copied,
                   const IROper *moved)
{
    int t = c->dest.temp_id;
    if (is_temp(moved, t)) return 1000;     /* the copy would destroy it */
    bool is_free = is_temp(copied, t) ||
                   (copied->kind == OPER_TEMP && sel->copied_to[t] == copied->temp_id);
    return !is_free + (moved->kind == OPER_IMM);
}

static bool reads(const Choice *c, int t)
{
    return is_temp(&c->if_true, t) || is_temp(&c->if_false, t);
}

static bool collect_choices(const Way *yes, const Way *no, Choice *choices, int *count)
{
    int n = 0;
    for (int s = 0; s < yes->set_count; s++) {
        IROper dest = yes->sets[s].dest;
        choices[n++] = (Choice){ dest, yes->sets[s].value, value_in(no, dest) };
    }
    for (int s = 0; s < no->set_count; s++) {
        IROper dest = no->sets[s].dest;
        bool   known = false;
        for (int k = 0; k < yes->set_count; k++)
            known |= is_temp(&dest, yes->sets[k].dest.temp_id);
        if (known) continue;
        if (n == MAX_SETS) return false;
        choices[n++] = (Choice){ dest, dest, no->sets[s].value };
    }
    /* The first result must not be needed for the second one */
    if (n == 2 && reads(&choices[1], choices[0].dest.temp_id)) {
        Choice c = choices[0]; choices[0] = choices[1]; choices[1] = c;
        if (reads(&choices[1], choices[0].dest.temp_id)) return false;
    }
    *count = n;
    return n > 0;
}

static bool select_values(Selects *sel, int i)
{
    IRFunc *fn = sel->fn;
    IRInstr jump = fn->instrs[i];
    if (jump.src1.kind != OPER_TEMP) return false;
    int cond = jump.src1.temp_id;

    Way falls, jumps;
    int end = read_ways(sel, i, &falls, &jumps);
    if (end < 0 || falls.calc_count + jumps.calc_count > MAX_CALCS) return false;

    bool   if_zero = jump.op == IR_JZ;      /* jumps if the condition is false */
    Choice choices[MAX_SETS];
    int    count;
    if (!collect_choices(if_zero ? &falls : &jumps, if_zero ? &jumps : &falls,
                         choices, &count))
        return false;

    /* The calculations come before the comparison, which sets the CPU flags */
    IRInstr calcs[MAX_CALCS];
    int     calc_count = 0;
    for (int k = 0; k < falls.calc_count; k++) calcs[calc_count++] = falls.calcs[k];
    for (int k = 0; k < jumps.calc_count; k++) calcs[calc_count++] = jumps.calcs[k];
    IRInstr *before = i > 0 ? &fn->instrs[i - 1] : NULL;
    bool compares = before && is_compare(before->op) && is_temp(&before->dest, cond);
    for (int k = 0; k < calc_count; k++)
        if (ir_uses(&calcs[k], cond) ||
            (compares && ir_uses(before, calcs[k].dest.temp_id)))
            return false;

    int normal = 0, inverted = 0;
    for (int k = 0; k < count; k++) {
        const Choice *c = &choices[k];
        if (is_temp(&c->dest, cond) || reads(c, cond)) return false;
        normal   += cost_of(sel, c, &c->if_false, &c->if_true);
        inverted += cost_of(sel, c, &c->if_true, &c->if_false);
    }
    bool invert = compares && sel->uses[cond] == 1 && inverted < normal;
    if ((invert ? inverted : normal) >= 1000) return false;

    /* The new instructions take the place of the old ones */
    int size = calc_count;
    for (int k = 0; k < count; k++) {
        const Choice *c = &choices[k];
        size += 1 + !is_temp(invert ? &c->if_true : &c->if_false, c->dest.temp_id);
    }
    if (size > end - i) return false;

    int     at  = compares ? i - 1 : i;
    IRInstr cmp = compares ? *before : jump;
    for (int k = 0; k < calc_count; k++) fn->instrs[at++] = calcs[k];
    if (compares) {
        if (invert) cmp.op = opposite(cmp.op);
        fn->instrs[at++] = cmp;
    }
    for (int k = 0; k < count; k++) {
        const Choice *c = &choices[k];
        const IROper *copied = invert ? &c->if_true  : &c->if_false;
        const IROper *moved  = invert ? &c->if_false : &c->if_true;
        if (!is_temp(copied, c->dest.temp_id))
            fn->instrs[at++] = (IRInstr){
                .op = copied->kind == OPER_IMM ? IR_LOAD_IMM : IR_MOV,
                .dest = c->dest, .src1 = *copied, .loc = jump.loc };
        if (!same_value(copied, moved))
            fn->instrs[at++] = (IRInstr){ .op = IR_CMOV, .dest = c->dest, .src1 = *moved,
                                          .src2 = jump.src1, .loc = jump.loc };
    }
    while (at < end) fn->instrs[at++] = (IRInstr){ .op = IR_NOP };
    sel->next_temp += MAX_CALCS;
    fn->temp_count  = sel->next_temp;
    return true;
}

static void select_func(IRFunc *fn)
{
    int labels = func_max_label(fn) + 1, branches = 0;
    for (int i = 0; i < fn->instr_count; i++)
        branches += fn->instrs[i].op == IR_JZ || fn->instrs[i].op == IR_JNZ;
    if (branches == 0) return;

    /* Every conversion can make new temps */
    size_t old = (size_t)fn->temp_count;
    size_t all = old + (size_t)(branches + 1) * 2 * MAX_CALCS;
    Selects sel = { fn, opt_count_uses(fn), opt_count_defs(fn),
                    (int *)xcalloc((size_t)labels + 1, sizeof(int)),
                    (int *)xmalloc(all * sizeof(int)), fn->temp_count };
    sel.uses = (int *)xrealloc(sel.uses, all * sizeof(int));
    sel.defs = (int *)xrealloc(sel.defs, all * sizeof(int));
    for (size_t t = old; t < all; t++) sel.uses[t] = sel.defs[t] = 1;
    memset(sel.copied_to, -1, all * sizeof(int));
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_JMP || ins->op == IR_JZ || ins->op == IR_JNZ)
            sel.refs[ins->dest.label_id]++;
        if (ins->op == IR_MOV && ins->dest.kind == OPER_TEMP && ins->src1.kind == OPER_TEMP)
            sel.copied_to[ins->src1.temp_id] = ins->dest.temp_id;
    }
    for (int i = 0; i < fn->instr_count; i++) {
        if (fn->instrs[i].op != IR_JZ && fn->instrs[i].op != IR_JNZ) continue;
        int target = fn->instrs[i].dest.label_id;
        sel.next_temp = fn->temp_count;
        if (select_values(&sel, i)) sel.refs[target]--;
    }
    free(sel.uses);
    free(sel.defs);
    free(sel.refs);
    free(sel.copied_to);
}

void opt_if_convert(IRProgram *ir)
{
    for (int i = 0; i < ir->func_count; i++) select_func(&ir->funcs[i]);
}
