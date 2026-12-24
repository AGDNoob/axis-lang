/*
 * opt_elim.c – Remove what nothing needs: results and stores.
 */

#include "axis_opt.h"
#include <string.h>
#include <stdlib.h>

int *opt_count_uses(const IRFunc *fn)
{
    int *uses = (int *)xcalloc((size_t)fn->temp_count + 1, sizeof(int));
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_NOP) continue;
        if (ins->src1.kind == OPER_TEMP) uses[ins->src1.temp_id]++;
        if (ins->src2.kind == OPER_TEMP) uses[ins->src2.temp_id]++;
        if (ins->dest.kind == OPER_TEMP && ir_reads_dest(ins->op))
            uses[ins->dest.temp_id]++;
    }
    return uses;
}

int *opt_count_defs(const IRFunc *fn)
{
    int *defs = (int *)xcalloc((size_t)fn->temp_count + 1, sizeof(int));
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op != IR_NOP && ins->dest.kind == OPER_TEMP &&
            ir_defines(ins, ins->dest.temp_id))
            defs[ins->dest.temp_id]++;
    }
    return defs;
}

/* ═════════════════════════════════════════════════════════════
 * Unused Results
 *
 * Removes calculations whose result nothing reads, and then those that only
 * they needed.
 * ═════════════════════════════════════════════════════════════ */

/* Does the instruction do nothing else than set its dest? */
static bool only_calculates(const IRInstr *ins)
{
    switch (ins->op) {
    case IR_NOP: case IR_LABEL: case IR_JMP: case IR_JZ: case IR_JNZ: case IR_RET:
    case IR_RET_VOID: case IR_ARG: case IR_CALL: case IR_SYSCALL: case IR_READ:
    case IR_WRITE:
        return false;
    default:
        return ins->dest.kind == OPER_TEMP && !ir_writes_memory(ins->op) &&
               !ir_can_trap(ins);
    }
}

void opt_remove_unused(IRFunc *fn)
{
    int *uses  = opt_count_uses(fn);
    int *sets  = (int *)xmalloc(((size_t)fn->temp_count + 1) * sizeof(int));
    int *other = (int *)xmalloc(((size_t)fn->instr_count + 1) * sizeof(int));
    int *list  = (int *)xmalloc(((size_t)fn->instr_count + 1) * sizeof(int));
    int  count = 0;

    /* sets[t] is one instruction that sets t, other[i] the next one after i.
     * The value that IR_CMOV reads from its own dest is no use. */
    memset(sets, -1, ((size_t)fn->temp_count + 1) * sizeof(int));
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (!only_calculates(ins)) continue;
        int t = ins->dest.temp_id;
        other[i] = sets[t];
        sets[t]  = i;
        if (ins->op == IR_CMOV) uses[t]--;
    }
    for (int t = 0; t < fn->temp_count; t++)
        for (int i = sets[t]; i >= 0 && uses[t] == 0; i = other[i]) list[count++] = i;

    while (count > 0) {
        IRInstr *ins = &fn->instrs[list[--count]];
        const IROper *ops[] = { &ins->src1, &ins->src2 };
        for (int k = 0; k < 2; k++) {
            if (ops[k]->kind != OPER_TEMP || ops[k]->temp_id == ins->dest.temp_id) continue;
            int t = ops[k]->temp_id;
            if (--uses[t] > 0) continue;
            for (int i = sets[t]; i >= 0; i = other[i]) list[count++] = i;
        }
        ins->op = IR_NOP;
    }
    free(uses);
    free(sets);
    free(other);
    free(list);
}

/* ═════════════════════════════════════════════════════════════
 * Dead Store Elimination
 *
 * Removes stores and copies
 *   - to parts of the frame that nothing in the function reads
 *   - that are overwritten in the same basic block, or followed by the end
 *     of the function, before anything reads them
 * ═════════════════════════════════════════════════════════════ */

typedef struct { int start, end; } ByteRange;

static bool range_is_read(const IRFunc *fn, const MemInfo *mem, ByteRange r)
{
    for (int i = 0; i < fn->instr_count; i++)
        if (mem_may_read(mem, &fn->instrs[i], r.start, r.end)) return true;
    return false;
}

/* Is what the store at index i writes gone before it is read? */
static bool store_is_overwritten(const IRFunc *fn, const MemInfo *mem, int i,
                                 ByteRange r)
{
    for (int j = i + 1; j < fn->instr_count; j++) {
        const IRInstr *ins = &fn->instrs[j];
        ByteRange later;
        switch (ins->op) {
        case IR_RET: case IR_RET_VOID:
            return true;            /* the frame ends here */
        case IR_LABEL: case IR_JMP: case IR_JZ: case IR_JNZ:
            return false;
        default:
            if (mem_may_read(mem, ins, r.start, r.end)) return false;
            if (mem_exact_store(ins, &later.start, &later.end) &&
                later.start <= r.start && later.end >= r.end)
                return true;
        }
    }
    return false;
}

bool opt_dead_store(IRFunc *fn)
{
    if (fn->instr_count == 0) return false;
    MemInfo *mem = mem_analyze(fn);
    bool     any = false;

    /* Most stores go to few places: remember the last answer per place */
    enum { CACHE_SIZE = 256 };
    struct { ByteRange range; bool known, is_read; } cache[CACHE_SIZE] = { 0 };

    for (int i = 0; i < fn->instr_count; i++) {
        IRInstr *ins = &fn->instrs[i];
        ByteRange r;
        if (!ir_writes_memory(ins->op) || !mem_store_range(mem, ins, &r.start, &r.end))
            continue;
        unsigned slot = ((unsigned)r.start * 31u + (unsigned)r.end) % CACHE_SIZE;
        if (!cache[slot].known || cache[slot].range.start != r.start ||
            cache[slot].range.end != r.end) {
            cache[slot].range   = r;
            cache[slot].is_read = range_is_read(fn, mem, r);
            cache[slot].known   = true;
        }
        if (!cache[slot].is_read || store_is_overwritten(fn, mem, i, r)) {
            ins->op = IR_NOP;
            any = true;
        }
    }
    mem_free(mem);

    int w = 0;
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op != IR_NOP) fn->instrs[w++] = fn->instrs[i];
    fn->instr_count = w;
    return any;
}
