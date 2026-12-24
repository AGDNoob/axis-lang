/*
 * ssa_mem.c – Values that are in memory and in a temp at the same time.
 *
 * A load of a place whose value is already known, from a load or a store that
 * surely came before, does not have to happen again.  What is known at the end
 * of a block holds for all blocks below it in the dominator tree, except for
 * places that are written on the way there.
 */

#include "axis_ssa.h"
#include "axis_opt.h"
#include <stdlib.h>
#include <string.h>

/* More values than this are not kept at the same time */
enum { MAX_KNOWN = 48 };

typedef struct {
    MemAccess at;
    IROper    value;            /* what is there: a temp or a constant */
    int       is_unsigned;      /* how a small value is extended in the temp,
                                 * -1 if that is not known */
} Known;

typedef struct {
    Known *list;
    int    count;
    int    children;            /* blocks that still need this list */
} BlockState;

typedef struct {
    SSAFunc    *sf;
    MemInfo    *mem;
    BlockState *state;          /* per block: known at its end */
    int        *writes;         /* all instructions that write memory; those of */
    int        *first_write;    /* block b start at writes[first_write[b]] */
    int        *seen;           /* block → the last search that visited it */
    int        *queue;
    int         searches;
    int64_t     budget;         /* comparisons that are left */
} Memory;

static bool same_oper(const IROper *a, const IROper *b)
{
    if (a->kind != b->kind) return false;
    return a->kind == OPER_NONE ||
           (a->kind == OPER_TEMP && a->temp_id == b->temp_id);
}

static bool same_place(const MemAccess *a, const MemAccess *b)
{
    int64_t at_a = a->disp, at_b = b->disp;
    if (a->base.kind == OPER_STACK && b->base.kind == OPER_STACK) {
        at_a += a->base.stack_off;
        at_b += b->base.stack_off;
    } else if (!same_oper(&a->base, &b->base)) {
        return false;
    }
    return at_a == at_b && a->size == b->size && same_oper(&a->index, &b->index) &&
           (a->index.kind == OPER_NONE || a->scale == b->scale);
}

/* Forget what ins may change */
static void forget(Memory *m, Known *known, int *count, const IRInstr *ins)
{
    int kept = 0;
    m->budget -= *count;
    for (int k = 0; k < *count; k++)
        if (!mem_writes(m->mem, ins, &known[k].at, true)) known[kept++] = known[k];
    *count = kept;
}

static void remember(Known *known, int *count, Known k)
{
    if (*count == MAX_KNOWN) {
        memmove(known, known + 1, (MAX_KNOWN - 1) * sizeof(Known));
        (*count)--;
    }
    known[(*count)++] = k;
}

static bool same_value(const IROper *a, const IROper *b, int size)
{
    if (a->kind == OPER_IMM && b->kind == OPER_IMM)
        return ir_canon(a->imm, size, true) == ir_canon(b->imm, size, true);
    return a->kind == OPER_TEMP && same_oper(a, b);
}

static int find(const Known *known, int count, const MemAccess *at)
{
    int k = count - 1;
    while (k >= 0 && !same_place(&known[k].at, at)) k--;
    return k;
}

/* Turn the load into an instruction that takes the known value */
static bool reuse(IRInstr *load, const Known *k)
{
    int  size = k->at.size;
    bool is_unsigned = load->op == IR_LOAD_VAR ? load->extra != 0
                                               : (load->extra & 0x100) != 0;
    IRInstr ins = { .op = IR_MOV, .dest = load->dest, .src1 = k->value,
                    .loc = load->loc };
    if (k->value.kind == OPER_IMM) {
        ins.op       = IR_LOAD_IMM;
        ins.src1.imm = ir_canon(k->value.imm, size, is_unsigned);
        ins.src1.size = size;
    } else if (size < 4 && k->is_unsigned != is_unsigned) {
        ins.op    = is_unsigned ? IR_ZEXT : IR_SEXT;
        ins.extra = size;
    } else if (size == 4 && k->value.size == 8) {
        ins.op = IR_TRUNC;
    } else if (k->value.size != size) {
        return false;
    }
    *load = ins;
    return true;
}

/* What is still known at the start of block b.  Everything between b and the
 * block above it in the dominator tree may have run in between. */
static int known_at_start(Memory *m, int b, Known *known)
{
    const SSABlock *blk = &m->sf->blocks[b];
    int above = blk->idom, count;
    if (above < 0 || above == b) return 0;
    count = m->state[above].count;
    if (count) memcpy(known, m->state[above].list, (size_t)count * sizeof(Known));
    if (blk->pred_count == 1) return count;

    int n = 0, search = ++m->searches;
    m->seen[above] = search;
    for (int p = 0; p < blk->pred_count; p++)
        if (m->seen[blk->preds[p]] != search) {
            m->seen[blk->preds[p]] = search;
            m->queue[n++] = blk->preds[p];
        }
    for (int i = 0; i < n && count > 0; i++) {
        int at = m->queue[i];
        const SSABlock *between = &m->sf->blocks[at];
        if (--m->budget < 0) return 0;
        for (int w = m->first_write[at]; w < m->first_write[at + 1]; w++)
            forget(m, known, &count, &m->sf->ir_func->instrs[m->writes[w]]);
        for (int p = 0; p < between->pred_count; p++)
            if (m->seen[between->preds[p]] != search) {
                m->seen[between->preds[p]] = search;
                m->queue[n++] = between->preds[p];
            }
    }
    return m->budget < 0 ? 0 : count;
}

static bool walk_block(Memory *m, int b)
{
    IRFunc *fn = m->sf->ir_func;
    Known   known[MAX_KNOWN];
    int     count = known_at_start(m, b, known);
    bool    changed = false;

    for (int i = m->sf->blocks[b].instr_start; i < m->sf->blocks[b].instr_end; i++) {
        IRInstr  *ins = &fn->instrs[i];
        MemAccess at;
        if (ins->op == IR_NOP) continue;
        if (!mem_access(ins, &at)) {
            if (ir_writes_memory(ins->op)) forget(m, known, &count, ins);
            continue;
        }

        int k = find(known, count, &at);
        if (at.is_store) {
            const IROper *value = ins->op == IR_STORE_VAR || ins->op == IR_STORE_IND
                                ? &ins->src1 : &ins->src2;
            if (k >= 0 && same_value(value, &known[k].value, at.size)) {
                *ins = (IRInstr){ .op = IR_NOP };       /* it is there already */
                continue;
            }
            forget(m, known, &count, ins);
            if (value->kind == OPER_IMM ||
                (value->kind == OPER_TEMP && value->size >= at.size))
                remember(known, &count, (Known){ at, *value, -1 });
            continue;
        }
        if (ins->dest.kind != OPER_TEMP || ins->dest.size != at.size) continue;
        if (k >= 0 && reuse(ins, &known[k])) {
            changed = true;
            continue;
        }
        bool is_unsigned = ins->op == IR_LOAD_VAR ? ins->extra != 0
                                                  : (ins->extra & 0x100) != 0;
        remember(known, &count, (Known){ at, ins->dest, is_unsigned });
    }

    BlockState *s = &m->state[b];
    s->children = m->sf->blocks[b].dom_child_count;
    if (s->children && count) {
        s->list  = (Known *)xmalloc((size_t)count * sizeof(Known));
        s->count = count;
        memcpy(s->list, known, (size_t)count * sizeof(Known));
    }
    int above = m->sf->blocks[b].idom;
    if (b != 0 && above >= 0 && --m->state[above].children == 0) {
        free(m->state[above].list);
        m->state[above] = (BlockState){ 0 };
    }
    return changed;
}

static void find_writes(Memory *m)
{
    const SSAFunc *sf = m->sf;
    int n = 0;
    for (int b = 0; b < sf->block_count; b++) {
        m->first_write[b] = n;
        for (int i = sf->blocks[b].instr_start; i < sf->blocks[b].instr_end; i++)
            if (ir_writes_memory(sf->ir_func->instrs[i].op)) m->writes[n++] = i;
    }
    m->first_write[sf->block_count] = n;
}

bool ssa_reuse_loads(SSAFunc *sf)
{
    size_t blocks = (size_t)sf->block_count, instrs = (size_t)sf->ir_func->instr_count;
    if (blocks == 0) return false;

    Memory m = { .sf = sf, .budget = 20000 + 50 * (int64_t)instrs };
    m.mem         = ssa_mem_analyze(sf);
    m.state       = (BlockState *)xcalloc(blocks, sizeof(BlockState));
    m.writes      = (int *)xmalloc((instrs + 1) * sizeof(int));
    m.first_write = (int *)xmalloc((blocks + 1) * sizeof(int));
    m.seen        = (int *)xcalloc(blocks, sizeof(int));
    m.queue       = (int *)xmalloc(blocks * sizeof(int));
    find_writes(&m);

    /* Depth first through the dominator tree, so that few lists are needed at
     * the same time */
    int  *todo = (int *)xmalloc(blocks * sizeof(int)), n = 0;
    bool changed = false;
    todo[n++] = 0;
    while (n > 0) {
        int b = todo[--n];
        changed |= walk_block(&m, b);
        const SSABlock *blk = &sf->blocks[b];
        for (int c = 0; c < blk->dom_child_count; c++) todo[n++] = blk->dom_children[c];
    }

    for (size_t b = 0; b < blocks; b++) free(m.state[b].list);
    free(todo);
    free(m.queue);
    free(m.seen);
    free(m.first_write);
    free(m.writes);
    free(m.state);
    mem_free(m.mem);
    return changed;
}
