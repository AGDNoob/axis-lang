/*
 * opt_loop.c – Loops with their condition at the end.
 */

#include "axis_ssa.h"
#include "axis_opt.h"
#include <string.h>
#include <stdlib.h>

/* ═════════════════════════════════════════════════════════════
 * Loop Inversion
 *
 *     top:                             top:
 *        condition                        condition
 *        jump to exit if false            jump to exit if false
 *        body                          before:
 *        jmp top                       body:
 *     exit:                               body
 *                                      latch:
 *                                         condition
 *                                         jump to body if true
 *                                      exit:
 *
 * An iteration has one jump less.  The first condition often has a known result
 * and goes away, and "before" is a place that only runs if the loop does, where
 * calculations from inside of the loop can move to.
 *
 * The condition is everything from the top to the jump out of the loop.  It may
 * have several of these jumps to the same exit ("a and b"), and jumps to the
 * start of the body ("a or b"), but nothing else can jump into it.
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    const IRFunc *fn;
    int     *label_at;      /* label → its instruction */
    int     *loop_end;      /* label → the last jump back to it, or -1 */
    int     *moved_to;      /* label → where jumps to it have to go now */
    int      label_count;   /* labels of the function; new ones have none of these */
    int      next_label;
    int      max_condition; /* instructions */
    IRInstr *out;
    int      count, cap;
} Loops;

static bool is_jump(IROpcode op)
{
    return op == IR_JMP || op == IR_JZ || op == IR_JNZ;
}

static void add(Loops *l, IRInstr ins)
{
    if (l->count == l->cap) {
        l->cap = l->cap * 2 + 64;
        l->out = (IRInstr *)xrealloc(l->out, (size_t)l->cap * sizeof(IRInstr));
    }
    if (is_jump(ins.op) && ins.dest.label_id < l->label_count)
        ins.dest.label_id = l->moved_to[ins.dest.label_id];
    l->out[l->count++] = ins;
}

static void add_range(Loops *l, int start, int end)
{
    for (int i = start; i < end; i++) add(l, l->fn->instrs[i]);
}

static void add_label(Loops *l, int label, SrcLoc loc)
{
    add(l, (IRInstr){ .op = IR_LABEL, .loc = loc,
                      .dest = { .kind = OPER_LABEL, .label_id = label } });
}

/* The last jump of the condition of the loop from top to end, or -1 */
static int find_condition(const Loops *l, int top, int end)
{
    int last = -1, body = -1;
    for (int i = top + 1; i < end && i - top <= l->max_condition; i++) {
        const IRInstr *ins = &l->fn->instrs[i];
        if (ins->op == IR_LABEL || ins->op == IR_JMP || ins->op == IR_RET ||
            ins->op == IR_RET_VOID)
            break;
        if (!is_jump(ins->op)) continue;

        int at = l->label_at[ins->dest.label_id];
        if (at >= top && at <= end) {
            if (at <= i || (body >= 0 && at != body)) break;
            body = at;
        } else {
            if (last >= 0 && ins->dest.label_id != l->fn->instrs[last].dest.label_id)
                break;
            if (body < 0 || body == i + 1) last = i;
        }
    }
    return last;
}

static void add_code(Loops *l, int start, int end);

static void add_loop(Loops *l, int top, int cond, int end)
{
    const IRInstr *code = l->fn->instrs;
    SrcLoc loc = code[top].loc;
    int top_label = code[top].dest.label_id;
    int before = l->next_label++, body = l->next_label++, latch = l->next_label++;

    /* Does the condition jump to the start of the body? */
    int start = -1, start_moved_to = -1, top_moved_to = l->moved_to[top_label];
    for (int i = top + 1; i <= cond; i++)
        if (is_jump(code[i].op) && l->label_at[code[i].dest.label_id] == cond + 1)
            start = code[i].dest.label_id;
    if (start >= 0) start_moved_to = l->moved_to[start];

    add(l, code[top]);                          /* others may jump to it */
    if (start >= 0) l->moved_to[start] = before;
    add_range(l, top + 1, cond + 1);
    add_label(l, before, loc);
    add_label(l, body, loc);

    if (start >= 0) l->moved_to[start] = body;
    l->moved_to[top_label] = latch;
    add_code(l, cond + 1, end);

    add_label(l, latch, loc);
    add_range(l, top + 1, cond);
    IRInstr back = code[cond];
    back.op = back.op == IR_JZ ? IR_JNZ : IR_JZ;
    back.dest.label_id = body;
    add(l, back);
    IRInstr leave = code[end];
    leave.dest = code[cond].dest;
    add(l, leave);

    l->moved_to[top_label] = top_moved_to;
    if (start >= 0) l->moved_to[start] = start_moved_to;
}

static void add_code(Loops *l, int start, int end)
{
    for (int i = start; i < end; i++) {
        const IRInstr *ins = &l->fn->instrs[i];
        int loop_end = ins->op == IR_LABEL ? l->loop_end[ins->dest.label_id] : -1;
        if (loop_end >= 0 && loop_end < end && l->fn->instrs[loop_end].op == IR_JMP) {
            int cond = find_condition(l, i, loop_end);
            if (cond >= 0) {
                add_loop(l, i, cond, loop_end);
                i = loop_end;
                continue;
            }
        }
        add(l, *ins);
    }
}

void opt_invert_loops(IRFunc *fn, OptLevel level)
{
    int   labels = func_max_label(fn) + 1;
    Loops l = { .fn = fn, .label_count = labels, .next_label = labels,
                .max_condition = level == OPT_Os ? 8 : 24 };
    size_t size = ((size_t)labels + 1) * sizeof(int);
    l.label_at = (int *)xmalloc(size);
    l.loop_end = (int *)xmalloc(size);
    l.moved_to = (int *)xmalloc(size);

    bool found = false;
    for (int i = 0; i < labels; i++) { l.loop_end[i] = -1; l.moved_to[i] = i; }
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op == IR_LABEL) l.label_at[fn->instrs[i].dest.label_id] = i;
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (is_jump(ins->op) && l.label_at[ins->dest.label_id] < i) {
            l.loop_end[ins->dest.label_id] = i;
            found = true;
        }
    }

    if (found) {
        add_code(&l, 0, fn->instr_count);
        fn->instrs = l.out;
        fn->instr_count = l.count;
        fn->instr_cap   = l.cap;
    }
    free(l.label_at);
    free(l.loop_end);
    free(l.moved_to);
}
