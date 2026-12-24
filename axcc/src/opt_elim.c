#include "axis_opt.h"
#include <string.h>
#include <stdlib.h>

/* ═════════════════════════════════════════════════════════════
 * Redundant Instruction Elimination
 *
 * For each instruction that writes a temp, scan forward within the
 * same basic block.  If the temp is re-defined before any read,
 * the original write is dead.  Side-effectful opcodes (CALL, WRITE,
 * READ, SYSCALL, stores, index/field stores) are never eliminated.
 * ═════════════════════════════════════════════════════════════ */

static bool has_side_effect(IROpcode op)
{
    switch (op) {
    case IR_CALL:
    case IR_WRITE:
    case IR_READ:
    case IR_SYSCALL:
    case IR_STORE_VAR:
    case IR_INDEX_STORE:
    case IR_FIELD_STORE:
    case IR_STORE_IND:
    case IR_MEMCPY:
    case IR_ARG:
    case IR_JMP:
    case IR_JZ:
    case IR_JNZ:
    case IR_RET:
    case IR_RET_VOID:
    case IR_LABEL:
    case IR_DIV:
    case IR_MOD:
        return true;
    default:
        return false;
    }
}

static bool oper_reads_temp(const IROper *o, int tid)
{
    return o->kind == OPER_TEMP && o->temp_id == tid;
}

static bool instr_reads_temp(const IRInstr *ins, int tid)
{
    return oper_reads_temp(&ins->src1, tid) ||
           oper_reads_temp(&ins->src2, tid) ||
           /* Some opcodes read from dest (e.g. INDEX_STORE uses dest as base) */
           (ins->op == IR_INDEX_STORE && oper_reads_temp(&ins->dest, tid)) ||
           (ins->op == IR_FIELD_STORE && oper_reads_temp(&ins->dest, tid)) ||
           (ins->op == IR_STORE_IND   && oper_reads_temp(&ins->dest, tid)) ||
           (ins->op == IR_MEMCPY      && oper_reads_temp(&ins->dest, tid)) ||
           /* CMOV reads dest as the default value (conditional write) */
           (ins->op == IR_CMOV        && oper_reads_temp(&ins->dest, tid));
}

static void rie_func(IRFunc *fn)
{
    if (fn->instr_count == 0) return;

    for (int i = 0; i < fn->instr_count; i++) {
        IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_NOP) continue;
        if (ins->dest.kind != OPER_TEMP) continue;
        if (has_side_effect(ins->op)) continue;

        int tid = ins->dest.temp_id;

        /* Scan forward within the basic block */
        bool dead = false;
        for (int j = i + 1; j < fn->instr_count; j++) {
            IRInstr *next = &fn->instrs[j];

            /* Basic-block boundary — stop scanning */
            if (next->op == IR_LABEL || next->op == IR_JMP ||
                next->op == IR_JZ   || next->op == IR_JNZ ||
                next->op == IR_RET  || next->op == IR_RET_VOID)
                break;

            /* temp is read — this instruction is needed */
            if (instr_reads_temp(next, tid))
                break;

            /* temp is re-defined — original write is dead */
            if (next->dest.kind == OPER_TEMP && next->dest.temp_id == tid) {
                dead = true;
                break;
            }
        }

        if (dead) ins->op = IR_NOP;
    }

    /* Compact: remove NOPs */
    int w = 0;
    for (int i = 0; i < fn->instr_count; i++) {
        if (fn->instrs[i].op != IR_NOP) {
            if (w != i) fn->instrs[w] = fn->instrs[i];
            w++;
        }
    }
    fn->instr_count = w;
}

void opt_rie(IRProgram *ir)
{
    for (int i = 0; i < ir->func_count; i++)
        rie_func(&ir->funcs[i]);
    if (ir->top_level.instr_count > 0)
        rie_func(&ir->top_level);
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

static void dse_func(IRFunc *fn)
{
    if (fn->instr_count == 0) return;
    MemInfo *mem = mem_analyze(fn);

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
        if (!cache[slot].is_read || store_is_overwritten(fn, mem, i, r))
            ins->op = IR_NOP;
    }
    mem_free(mem);

    int w = 0;
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op != IR_NOP) fn->instrs[w++] = fn->instrs[i];
    fn->instr_count = w;
}

void opt_dead_store(IRProgram *ir)
{
    for (int i = 0; i < ir->func_count; i++)
        dse_func(&ir->funcs[i]);
    if (ir->top_level.instr_count > 0)
        dse_func(&ir->top_level);
}

