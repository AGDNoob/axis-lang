/*
 * ssa_place.c – Move calculations to the place where they are needed.
 *
 * Three things, all on SSA form, where a calculation has the same result
 * everywhere:
 *
 *   - If a result is only used in one of the ways after a condition, or after a
 *     loop, it is calculated there.
 *
 *   - Between a calculation and the next one that waits for its result goes one
 *     that does not have to wait.
 *
 *   - The next value of a loop variable is calculated after the last use of the
 *     old one.  Then both can have the same register, and the loop ends without
 *     copying one to the other.
 */

#include "axis_ssa.h"
#include "axis_opt.h"
#include <stdlib.h>
#include <string.h>

/* Looks at this many uses of a value and blocks above a use, not more */
#define MAX_STEPS 40

/* Distance between the keys of two instructions in the beginning */
#define KEY_STEP ((int64_t)1 << 31)

typedef struct {
    SSAFunc  *sf;
    IRInstr  *code;
    SSALoops  ls;
    int      *def;                  /* temp → its instruction, or -1 */
    int      *uses, *first_use;     /* uses of t: first_use[t] to first_use[t + 1];
                                     * an instruction, or -1 - block for a phi
                                     * that takes the value from this block */
    int      *block_of;             /* instruction → block, or -1 */
    int64_t  *key;                  /* instruction → grows inside of a block */
    int      *prev, *next;          /* the order inside of the blocks */
    int      *first, *last;         /* block → instructions, or -1 */
} Place;

static bool is_temp(const IROper *op, int t)
{
    return op->kind == OPER_TEMP && op->temp_id == t;
}

static bool can_move(const IRInstr *ins)
{
    if (ins->dest.kind != OPER_TEMP || ir_can_trap(ins)) return false;
    switch (ins->op) {
    case IR_ADD: case IR_SUB: case IR_MUL: case IR_MULHI: case IR_DIV: case IR_MOD:
    case IR_NEG: case IR_BIT_AND: case IR_BIT_OR: case IR_BIT_XOR:
    case IR_SHL: case IR_SHR: case IR_ROL: case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
    case IR_CMP_EQ: case IR_CMP_NE: case IR_CMP_LT: case IR_CMP_LE: case IR_CMP_GT:
    case IR_CMP_GE: case IR_LOG_NOT: case IR_LEA:
        return true;
    default:
        return false;
    }
}

/* ── The order of the instructions ────────────────────────── */

static void take_out(Place *pl, int i)
{
    int b = pl->block_of[i], before = pl->prev[i], after = pl->next[i];
    if (before >= 0) pl->next[before] = after;
    else             pl->first[b] = after;
    if (after >= 0)  pl->prev[after] = before;
    else             pl->last[b] = before;
}

/* Move instruction i into block b, directly before 'after' (-1 = at the end).
 * Returns false if there is no key left between its new neighbours. */
static bool move_before(Place *pl, int i, int b, int after)
{
    int     before = after >= 0 ? pl->prev[after] : pl->last[b];
    int64_t low    = before >= 0 ? pl->key[before] : -KEY_STEP;
    int64_t key    = after >= 0 ? low + (pl->key[after] - low) / 2 : low + KEY_STEP;
    if (before == i || after == i || key == low) return false;

    take_out(pl, i);
    pl->block_of[i] = b;
    pl->key[i]  = key;
    pl->prev[i] = before;
    pl->next[i] = after;
    if (before >= 0) pl->next[before] = i;
    else             pl->first[b] = i;
    if (after >= 0)  pl->prev[after] = i;
    else             pl->last[b] = i;
    return true;
}

/* The arguments of a call stay together, and so do a comparison and the jump
 * that uses it: the place before i where something else can go */
static int before_group(const Place *pl, int i)
{
    int before = pl->prev[i];
    if (pl->code[i].op == IR_ARG || ir_is_call(pl->code[i].op)) {
        while (before >= 0 && pl->code[before].op == IR_ARG) {
            i = before;
            before = pl->prev[i];
        }
    } else if (ir_ends_block(pl->code[i].op) && before >= 0 &&
               ir_is_cmp(pl->code[before].op) &&
               pl->code[before].dest.kind == OPER_TEMP &&
               is_temp(&pl->code[i].src1, pl->code[before].dest.temp_id)) {
        i = before;
    }
    return i;
}

/* ── Calculate later ──────────────────────────────────────── */

static int block_of_use(const Place *pl, int use)
{
    return use < 0 ? -1 - use : pl->block_of[use];
}

/* The lowest block from which all uses of t can be reached, or -1 */
static int block_above_uses(const Place *pl, int t, int def_block)
{
    int above = -1, steps = 0;
    if (pl->first_use[t + 1] - pl->first_use[t] > MAX_STEPS) return -1;
    for (int u = pl->first_use[t]; u < pl->first_use[t + 1]; u++) {
        int b = block_of_use(pl, pl->uses[u]);
        if (b == def_block) return -1;
        if (above < 0) above = b;
        while (!ssa_dominates(pl->sf, above, b)) {
            above = pl->sf->blocks[above].idom;
            if (above < 0 || ++steps > MAX_STEPS) return -1;
        }
    }
    return above;
}

/* Is the operand needed in block b or below it anyway? */
static bool is_needed_below(const Place *pl, const IROper *op, int b, int except)
{
    if (op->kind != OPER_TEMP) return true;
    int end = AXIS_MIN(pl->first_use[op->temp_id + 1],
                       pl->first_use[op->temp_id] + MAX_STEPS);
    for (int u = pl->first_use[op->temp_id]; u < end; u++)
        if (pl->uses[u] != except &&
            ssa_dominates(pl->sf, b, block_of_use(pl, pl->uses[u])))
            return true;
    return false;
}

static void sink(Place *pl, int i)
{
    const IRInstr *ins = &pl->code[i];
    int t = ins->dest.temp_id, from = pl->block_of[i];
    int b = block_above_uses(pl, t, from);
    if (b < 0) return;

    /* Not into a loop, and as far out of loops as possible */
    int best = -1, depth = 0;
    for (int steps = 0; b != from; b = pl->sf->blocks[b].idom) {
        if (b < 0 || ++steps > MAX_STEPS) return;
        int l = pl->ls.loop_of[b];
        int d = l < 0 ? 0 : pl->ls.loops[l].depth;
        if (l >= 0 && !ssa_in_loop(&pl->ls, from, l)) continue;
        if (best < 0 || d < depth) { best = b; depth = d; }
    }
    if (best < 0) return;

    /* The result needs a register for a shorter time, but the operands may need
     * one for longer.  In a loop that can also mean another copy. */
    int  longer = !is_needed_below(pl, &ins->src1, best, i) +
                  !is_needed_below(pl, &ins->src2, best, i);
    bool leaves = pl->ls.loop_of[from] != pl->ls.loop_of[best];
    if (longer > !leaves) return;

    int before = -1;
    for (int u = pl->first_use[t]; u < pl->first_use[t + 1]; u++) {
        int use = pl->uses[u];
        if (use >= 0 && pl->block_of[use] == best &&
            (before < 0 || pl->key[use] < pl->key[before]))
            before = use;
    }
    if (before < 0 && pl->last[best] >= 0 && ir_ends_block(pl->code[pl->last[best]].op))
        before = pl->last[best];
    if (before >= 0) before = before_group(pl, before);
    move_before(pl, i, best, before);
}

/* ── Independent calculations next to each other ──────────── */

/* An instruction that only sets a temp, and may change places with others */
static bool is_calculation(const IRInstr *ins)
{
    MemAccess at;
    return can_move(ins) || (mem_access(ins, &at) && !at.is_store);
}

/* Is instruction i the last one that needs the operand? */
static bool is_last_use(const Place *pl, const IROper *op, int i)
{
    if (op->kind != OPER_TEMP) return false;
    int from = pl->first_use[op->temp_id], to = pl->first_use[op->temp_id + 1];
    if (to - from > MAX_STEPS) return false;
    for (int u = from; u < to; u++) {
        int use = pl->uses[u];
        if (use < 0 || pl->block_of[use] != pl->block_of[i] || pl->key[use] > pl->key[i])
            return false;
    }
    return true;
}

/* b waits for the result of a, but c could start at the same time: a, c, b.
 * Only if the result of c can take the register of an operand. */
static void spread(Place *pl, int block)
{
    for (int a = pl->first[block]; a >= 0; a = pl->next[a]) {
        int b = pl->next[a], c = b < 0 ? -1 : pl->next[b];
        if (c < 0) return;
        const IRInstr *x = &pl->code[a], *y = &pl->code[b], *z = &pl->code[c];
        if (is_calculation(x) && is_calculation(y) && is_calculation(z) &&
            !ir_is_cmp(z->op) && ir_uses(y, x->dest.temp_id) &&
            !ir_uses(z, x->dest.temp_id) && !ir_uses(z, y->dest.temp_id) &&
            (is_last_use(pl, &z->src1, c) || is_last_use(pl, &z->src2, c)))
            move_before(pl, c, block, b);
    }
}

/* ── Loop variables ───────────────────────────────────────── */

/* Where the code generator reads the operands of instruction i: a load can
 * become part of the only instruction that uses the value */
static int read_at(const Place *pl, int i)
{
    const IRInstr *ins = &pl->code[i];
    MemAccess at;
    if (!mem_access(ins, &at) || at.is_store || ins->dest.kind != OPER_TEMP) return i;
    int t = ins->dest.temp_id, use = pl->uses[pl->first_use[t]];
    if (pl->first_use[t + 1] - pl->first_use[t] != 1 || use < 0 ||
        pl->block_of[use] != pl->block_of[i] || !can_move(&pl->code[use]))
        return i;
    return use;
}

/* Calculate 'next', the next value of the loop variable, after the last use of
 * the variable in the same block */
static void place_step(Place *pl, int variable, int next)
{
    int d = pl->def[next];
    if (d < 0 || pl->block_of[d] < 0 || !can_move(&pl->code[d])) return;
    if (pl->first_use[variable + 1] - pl->first_use[variable] > MAX_STEPS ||
        pl->first_use[next + 1] - pl->first_use[next] > MAX_STEPS)
        return;

    int b = pl->block_of[d], last = -1;
    for (int u = pl->first_use[variable]; u < pl->first_use[variable + 1]; u++) {
        int use = pl->uses[u];
        if (use < 0 || pl->block_of[use] != b) continue;
        use = read_at(pl, use);
        if (pl->key[use] > pl->key[d] && (last < 0 || pl->key[use] > pl->key[last]))
            last = use;
    }
    if (last < 0) return;
    while (pl->code[last].op == IR_ARG && pl->next[last] >= 0) last = pl->next[last];

    for (int u = pl->first_use[next]; u < pl->first_use[next + 1]; u++) {
        int use = pl->uses[u];
        if (use >= 0 && pl->block_of[use] == b && pl->key[use] <= pl->key[last]) return;
    }
    int after = pl->next[last];
    if (after < 0 || before_group(pl, after) != after) return;
    move_before(pl, d, b, after);
}

/* ── All together ─────────────────────────────────────────── */

/* Count the uses of each temp, or put them into pl->uses */
static void each_use(Place *pl, bool count)
{
    const SSAFunc *sf = pl->sf;
    for (int b = 0; b < sf->block_count; b++) {
        const SSABlock *blk = &sf->blocks[b];
        for (int p = 0; p < blk->phi_count; p++) {
            const SSAPhi *phi = &blk->phis[p];
            for (int a = 0; a < phi->arg_count && !phi->eliminated; a++) {
                if (phi->args[a] < 0) continue;
                if (count) pl->first_use[phi->args[a] + 1]++;
                else       pl->uses[pl->first_use[phi->args[a]]++] = -1 - phi->arg_blocks[a];
            }
        }
        for (int i = blk->instr_start; i < blk->instr_end; i++) {
            const IRInstr *ins = &pl->code[i];
            if (ins->op == IR_NOP) continue;
            const IROper *ops[] = { &ins->src1, &ins->src2, &ins->dest };
            for (int k = 0; k < 2 + ir_reads_dest(ins->op); k++) {
                if (ops[k]->kind != OPER_TEMP) continue;
                if (count) pl->first_use[ops[k]->temp_id + 1]++;
                else       pl->uses[pl->first_use[ops[k]->temp_id]++] = i;
            }
        }
    }
}

static void find_uses(Place *pl)
{
    int count = pl->sf->ssa_temp_count;
    pl->first_use = (int *)xcalloc((size_t)count + 1, sizeof(int));
    each_use(pl, true);
    for (int t = 0; t < count; t++) pl->first_use[t + 1] += pl->first_use[t];
    pl->uses = (int *)xmalloc(((size_t)pl->first_use[count] + 1) * sizeof(int));
    each_use(pl, false);
    /* Filling in moved every start to the end, where the next temp starts */
    memmove(pl->first_use + 1, pl->first_use, (size_t)count * sizeof(int));
    pl->first_use[0] = 0;
}

static void read_order(Place *pl)
{
    const SSAFunc *sf = pl->sf;
    size_t n = (size_t)sf->ir_func->instr_count + 1;
    pl->def      = (int *)xmalloc(((size_t)sf->ssa_temp_count + 1) * sizeof(int));
    pl->block_of = (int *)xmalloc(n * sizeof(int));
    pl->key      = (int64_t *)xmalloc(n * sizeof(int64_t));
    pl->prev     = (int *)xmalloc(n * sizeof(int));
    pl->next     = (int *)xmalloc(n * sizeof(int));
    pl->first    = (int *)xmalloc(((size_t)sf->block_count + 1) * sizeof(int));
    pl->last     = (int *)xmalloc(((size_t)sf->block_count + 1) * sizeof(int));
    memset(pl->def, -1, ((size_t)sf->ssa_temp_count + 1) * sizeof(int));
    memset(pl->block_of, -1, n * sizeof(int));

    for (int b = 0; b < sf->block_count; b++) {
        pl->first[b] = pl->last[b] = -1;
        for (int i = sf->blocks[b].instr_start; i < sf->blocks[b].instr_end; i++) {
            if (pl->code[i].op == IR_NOP) continue;
            pl->block_of[i] = b;
            pl->key[i]  = i * KEY_STEP;
            pl->prev[i] = pl->last[b];
            pl->next[i] = -1;
            if (pl->last[b] >= 0) pl->next[pl->last[b]] = i;
            else                  pl->first[b] = i;
            pl->last[b] = i;
            if (pl->code[i].dest.kind == OPER_TEMP && !ir_reads_dest(pl->code[i].op))
                pl->def[pl->code[i].dest.temp_id] = i;
        }
    }
}

static void write_order(Place *pl)
{
    SSAFunc *sf = pl->sf;
    IRFunc  *fn = sf->ir_func;
    IRInstr *out = (IRInstr *)arena_alloc(sf->arena, ((size_t)fn->instr_count + 1) *
                                                     sizeof(IRInstr));
    int n = 0;
    for (int b = 0; b < sf->block_count; b++) {
        sf->blocks[b].instr_start = n;
        for (int i = pl->first[b]; i >= 0; i = pl->next[i]) {
            out[n++] = pl->code[i];
            if (pl->code[i].dest.kind == OPER_TEMP && !ir_reads_dest(pl->code[i].op))
                sf->def_block[pl->code[i].dest.temp_id] = b;
        }
        sf->blocks[b].instr_end = n;
    }
    fn->instr_cap   = fn->instr_count + 1;
    fn->instr_count = n;
    fn->instrs      = out;
}

void ssa_place(SSAFunc *sf)
{
    Place pl = { .sf = sf, .code = sf->ir_func->instrs };
    if (sf->block_count < 2) return;
    ssa_find_loops(&pl.ls, sf);
    read_order(&pl);
    find_uses(&pl);

    /* What uses a result moves first, so that the calculation can follow */
    for (int o = sf->block_count - 1; o >= 0; o--) {
        int b = pl.ls.order[o];
        for (int i = pl.last[b], before; i >= 0; i = before) {
            before = pl.prev[i];
            if (can_move(&pl.code[i])) sink(&pl, i);
        }
    }
    for (int b = 0; b < sf->block_count; b++) spread(&pl, b);
    for (int l = 0; l < pl.ls.count; l++) {
        const SSABlock *header = &sf->blocks[pl.ls.loops[l].header];
        for (int p = 0; p < header->phi_count; p++) {
            const SSAPhi *phi = &header->phis[p];
            for (int a = 0; a < phi->arg_count && !phi->eliminated; a++)
                if (phi->args[a] >= 0 && ssa_in_loop(&pl.ls, phi->arg_blocks[a], l))
                    place_step(&pl, phi->dest, phi->args[a]);
        }
    }
    write_order(&pl);

    ssa_free_loops(&pl.ls);
    free(pl.def);
    free(pl.uses);
    free(pl.first_use);
    free(pl.block_of);
    free(pl.key);
    free(pl.prev);
    free(pl.next);
    free(pl.first);
    free(pl.last);
}
