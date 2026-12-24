/*
 * ssa_loop.c – Loop passes on SSA form.
 *
 * What has the same value in every iteration is calculated once, before the
 * loop.  opt_invert_loops has made sure that the block before the loop only
 * runs if the loop does.
 */

#include "axis_ssa.h"
#include "axis_opt.h"
#include <stdlib.h>
#include <string.h>

/* ── Loops ────────────────────────────────────────────────── */

/* Can the program do something else here than calculate? */
static bool is_observable(const IRInstr *ins)
{
    return ins->op != IR_NOP && ins->op != IR_MEMCPY &&
           (ir_is_call(ins->op) || ir_can_trap(ins) || ins->op == IR_RET ||
            ins->op == IR_RET_VOID);
}

static bool leads_only_to(const SSAFunc *sf, int block, int next)
{
    const SSABlock *blk = &sf->blocks[block];
    if (blk->succ_count != 1 || blk->succs[0] != next) return false;
    if (blk->instr_end == blk->instr_start) return true;
    IROpcode last = sf->ir_func->instrs[blk->instr_end - 1].op;
    return last != IR_JZ && last != IR_JNZ;
}

/* All blocks that can reach a jump back to the header without leaving through
 * it.  mark[b] == l means that b belongs to loop l. */
static void collect_loop(const SSAFunc *sf, SSALoop *loop, int l, int *mark, int *list)
{
    const SSABlock *header = &sf->blocks[loop->header];
    int n = 0, outside = 0;
    mark[loop->header] = l;
    list[n++] = loop->header;
    loop->before = -1;
    for (int p = 0; p < header->pred_count; p++) {
        int pred = header->preds[p];
        if (!ssa_dominates(sf, loop->header, pred)) {
            loop->before = pred;
            outside++;
        } else if (mark[pred] != l) {
            mark[pred] = l;
            list[n++] = pred;
        }
    }
    for (int i = 1; i < n; i++) {
        const SSABlock *blk = &sf->blocks[list[i]];
        for (int p = 0; p < blk->pred_count; p++) {
            int pred = blk->preds[p];
            if (mark[pred] == l || !ssa_dominates(sf, loop->header, pred)) continue;
            mark[pred] = l;
            list[n++] = pred;
        }
    }
    if (outside != 1 || !leads_only_to(sf, loop->before, loop->header))
        loop->before = -1;
    loop->block_count = n;
    loop->blocks = (int *)xmalloc((size_t)n * sizeof(int));
    memcpy(loop->blocks, list, (size_t)n * sizeof(int));
}

void ssa_find_loops(SSALoops *ls, SSAFunc *sf)
{
    size_t blocks = (size_t)sf->block_count;
    int headers = 0, n = 0;
    memset(ls, 0, sizeof(*ls));
    ls->sf = sf;
    for (int b = 0; b < sf->block_count; b++) headers += sf->blocks[b].is_loop_header;

    ls->loops   = (SSALoop *)xcalloc((size_t)headers + 1, sizeof(SSALoop));
    ls->loop_of = (int *)xmalloc(blocks * sizeof(int));
    ls->order   = (int *)xmalloc(blocks * sizeof(int));
    int *mark   = (int *)xmalloc(blocks * sizeof(int));
    int *list   = (int *)xmalloc(blocks * sizeof(int));
    memset(ls->loop_of, -1, blocks * sizeof(int));
    memset(mark, -1, blocks * sizeof(int));

    ls->order[n++] = 0;
    for (int i = 0; i < n; i++) {
        const SSABlock *blk = &sf->blocks[ls->order[i]];
        for (int c = 0; c < blk->dom_child_count; c++) ls->order[n++] = blk->dom_children[c];
    }
    /* The header of an outer loop is above the ones inside */
    for (int i = 0; i < n; i++) {
        int b = ls->order[i];
        if (!sf->blocks[b].is_loop_header) continue;
        int   l    = ls->count++;
        SSALoop *loop = &ls->loops[l];
        loop->header = b;
        loop->parent = ls->loop_of[b];
        loop->depth  = loop->parent < 0 ? 1 : ls->loops[loop->parent].depth + 1;
        if (loop->parent >= 0) ls->loops[loop->parent].has_inner = true;
        collect_loop(sf, loop, l, mark, list);
        loop->is_quiet = true;
        for (int k = 0; k < loop->block_count; k++) {
            const SSABlock *blk = &sf->blocks[loop->blocks[k]];
            ls->loop_of[loop->blocks[k]] = l;
            for (int j = blk->instr_start; j < blk->instr_end; j++)
                if (is_observable(&sf->ir_func->instrs[j])) loop->is_quiet = false;
        }
    }
    /* Blocks that nothing leads to are in no list */
    for (int b = 0; n < sf->block_count && b < sf->block_count; b++)
        if (b != 0 && sf->blocks[b].idom < 0) ls->order[n++] = b;
    free(mark);
    free(list);
}

void ssa_free_loops(SSALoops *ls)
{
    for (int l = 0; l < ls->count; l++) free(ls->loops[l].blocks);
    free(ls->loops);
    free(ls->loop_of);
    free(ls->order);
}

bool ssa_in_loop(const SSALoops *ls, int block, int l)
{
    int at = ls->loop_of[block];
    while (at >= 0 && ls->loops[at].depth > ls->loops[l].depth) at = ls->loops[at].parent;
    return at == l;
}

/* ── Instructions with the same result in every iteration ─── */

typedef struct {
    SSALoops ls;
    MemInfo *mem;           /* created when the first load needs it */
    int     *def;           /* temp → its instruction, -1 for a phi */
    int     *target;        /* instruction → block where it goes, or -1 */
    int     *moved;         /* the instructions with a target, in order */
    int      moved_count;
    int64_t  budget;        /* comparisons of loads and stores that are left */
} Motion;

static bool is_outside(const Motion *m, const IROper *op, int l)
{
    if (op->kind != OPER_TEMP) return true;
    int b = m->ls.sf->def_block[op->temp_id];
    return b < 0 || !ssa_in_loop(&m->ls, b, l);
}

/* Is it worth a register to have the result before the loop?  A comparison and
 * the jump after it are one instruction anyway, and constants are operands. */
static bool is_worth_moving(const IRInstr *ins)
{
    switch (ins->op) {
    case IR_ADD: case IR_SUB: case IR_MUL: case IR_MULHI: case IR_DIV: case IR_MOD:
    case IR_NEG: case IR_BIT_AND: case IR_BIT_OR: case IR_BIT_XOR:
    case IR_SHL: case IR_SHR: case IR_ROL: case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
        return !ir_can_trap(ins);
    case IR_LEA:
        return ins->src2.kind == OPER_TEMP;
    default:
        return false;
    }
}

/* Is the address surely valid?  An index that is always the same can still be
 * wrong, if the load is behind a condition that is never true. */
static bool is_in_variable(const Motion *m, const MemAccess *at)
{
    const IRFunc *fn = m->ls.sf->ir_func;
    if (at->index.kind != OPER_NONE) return false;
    if (at->base.kind == OPER_STACK) {
        int64_t start = (int64_t)at->base.stack_off + at->disp;
        const IRObject *o = start < 0 ? ir_object_at(fn, (int)start) : NULL;
        return o && start + at->size <= (int64_t)o->offset + o->size;
    }
    int d = at->base.kind == OPER_TEMP ? m->def[at->base.temp_id] : -1;
    if (d < 0 || fn->instrs[d].op != IR_LOAD_VAR) return false;
    for (int p = 0; p < fn->param_count; p++) {
        const IRParamInfo *info = &fn->param_info[p];
        if (info->copy_size > 0 && info->offset == fn->instrs[d].src1.stack_off)
            return at->disp >= 0 && (int64_t)at->disp + at->size <= info->copy_size;
    }
    return false;
}

/* Is the load part of a valid program at the start of every iteration, or can
 * its address not be wrong at all? */
static bool can_load_early(const Motion *m, const MemAccess *at, int i, int b, int l)
{
    const IRFunc *fn   = m->ls.sf->ir_func;
    const SSALoop   *loop = &m->ls.loops[l];
    if (is_in_variable(m, at)) return true;
    if (b == loop->header) {
        for (int k = m->ls.sf->blocks[b].instr_start; k < i; k++)
            if (is_observable(&fn->instrs[k])) return false;
        return true;
    }
    if (loop->has_inner || !loop->is_quiet) return false;
    for (int k = 0; k < loop->block_count; k++) {
        const SSABlock *blk = &m->ls.sf->blocks[loop->blocks[k]];
        for (int s = 0; s < blk->succ_count; s++)
            if ((blk->succs[s] == loop->header || !ssa_in_loop(&m->ls, blk->succs[s], l)) &&
                !ssa_dominates(m->ls.sf, b, loop->blocks[k]))
                return false;
    }
    return true;
}

/* Could something in the loop change what is loaded? */
static bool is_written_in(Motion *m, const MemAccess *at, int l)
{
    const SSAFunc *sf   = m->ls.sf;
    const SSALoop    *loop = &m->ls.loops[l];
    if (!m->mem) m->mem = ssa_mem_analyze(sf);
    for (int k = 0; k < loop->block_count; k++) {
        const SSABlock *blk = &sf->blocks[loop->blocks[k]];
        for (int i = blk->instr_start; i < blk->instr_end; i++) {
            const IRInstr *ins = &sf->ir_func->instrs[i];
            if (--m->budget < 0) return true;
            if (ir_writes_memory(ins->op) && mem_writes(m->mem, ins, at, true))
                return true;
        }
    }
    return false;
}

/* The block to which instruction i of block b can move, or -1 */
static int find_target(Motion *m, int i, int b)
{
    const IRInstr *ins = &m->ls.sf->ir_func->instrs[i];
    MemAccess at;
    bool is_load = mem_access(ins, &at) && !at.is_store;
    if (ins->dest.kind != OPER_TEMP || (!is_load && !is_worth_moving(ins))) return -1;

    int target = -1;
    for (int l = m->ls.loop_of[b]; l >= 0; l = m->ls.loops[l].parent) {
        if (m->ls.loops[l].before < 0 || !is_outside(m, &ins->src1, l) ||
            !is_outside(m, &ins->src2, l))
            break;
        if (is_load && (!can_load_early(m, &at, i, target < 0 ? b : target, l) ||
                        is_written_in(m, &at, l)))
            break;
        target = m->ls.loops[l].before;
    }
    return target;
}

/* Build the instructions again, with every moved one at the end of its target */
static void move_instructions(Motion *m)
{
    SSAFunc *sf = m->ls.sf;
    IRFunc  *fn = sf->ir_func;
    int     *next = (int *)xmalloc((size_t)(m->moved_count + 1) * sizeof(int));
    int     *first = (int *)xmalloc((size_t)sf->block_count * sizeof(int));
    int     *last  = (int *)xmalloc((size_t)sf->block_count * sizeof(int));
    memset(first, -1, (size_t)sf->block_count * sizeof(int));
    for (int k = 0; k < m->moved_count; k++) {
        int b = m->target[m->moved[k]];
        if (first[b] < 0) first[b] = k;
        else              next[last[b]] = k;
        last[b] = k;
        next[k] = -1;
    }

    IRInstr *out = (IRInstr *)arena_alloc(sf->arena,
                                          (size_t)(fn->instr_count + 1) * sizeof(IRInstr));
    int n = 0;
    for (int b = 0; b < sf->block_count; b++) {
        SSABlock *blk = &sf->blocks[b];
        int start = n, end = blk->instr_end;
        bool jumps = end > blk->instr_start && fn->instrs[end - 1].op == IR_JMP;
        for (int i = blk->instr_start; i < end - jumps; i++)
            if (m->target[i] < 0) out[n++] = fn->instrs[i];
        for (int k = first[b]; k >= 0; k = next[k]) out[n++] = fn->instrs[m->moved[k]];
        if (jumps) out[n++] = fn->instrs[end - 1];
        blk->instr_start = start;
        blk->instr_end   = n;
    }
    fn->instrs      = out;
    fn->instr_count = n;
    fn->instr_cap   = fn->instr_count + 1;
    free(next);
    free(first);
    free(last);
}

void ssa_licm(SSAFunc *sf)
{
    IRFunc *fn = sf->ir_func;
    Motion  m  = { .budget = 20000 + 50 * (int64_t)fn->instr_count };
    ssa_find_loops(&m.ls, sf);
    if (m.ls.count == 0) {
        ssa_free_loops(&m.ls);
        return;
    }

    m.def    = (int *)xmalloc((size_t)(sf->ssa_temp_count + 1) * sizeof(int));
    m.target = (int *)xmalloc((size_t)(fn->instr_count + 1) * sizeof(int));
    m.moved  = (int *)xmalloc((size_t)(fn->instr_count + 1) * sizeof(int));
    memset(m.def, -1, (size_t)(sf->ssa_temp_count + 1) * sizeof(int));
    memset(m.target, -1, (size_t)(fn->instr_count + 1) * sizeof(int));
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op != IR_NOP && fn->instrs[i].dest.kind == OPER_TEMP &&
            !ir_reads_dest(fn->instrs[i].op))
            m.def[fn->instrs[i].dest.temp_id] = i;

    for (int o = 0; o < sf->block_count; o++) {
        int b = m.ls.order[o];
        if (m.ls.loop_of[b] < 0) continue;
        for (int i = sf->blocks[b].instr_start; i < sf->blocks[b].instr_end; i++) {
            int target = find_target(&m, i, b);
            if (target < 0) continue;
            m.target[i] = target;
            m.moved[m.moved_count++] = i;
            sf->def_block[fn->instrs[i].dest.temp_id] = target;
        }
    }
    if (m.moved_count > 0) move_instructions(&m);

    if (m.mem) mem_free(m.mem);
    free(m.def);
    free(m.target);
    free(m.moved);
    ssa_free_loops(&m.ls);
}
