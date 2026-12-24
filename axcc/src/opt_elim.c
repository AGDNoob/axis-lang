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
 * Removes STORE_VAR instructions
 *   - to slots that nothing in the function reads
 *   - whose slot is stored again in the same basic block before
 *     anything reads it
 * ═════════════════════════════════════════════════════════════ */

static bool ranges_overlap(int a, int a_size, int b, int b_size)
{
    return a < b + b_size && b < a + a_size;
}

/* Can ins read the slot? */
static bool may_read_slot(const IRInstr *ins, int escape_base, int offset, int size)
{
    if (ins->op == IR_LOAD_VAR)
        return ranges_overlap(ins->src1.stack_off, ins->src1.size, offset, size);
    return offset + size > opt_read_base(ins, escape_base);
}

/* Is the store at index i overwritten before it is read? */
static bool store_is_overwritten(const IRFunc *fn, int i, int escape_base)
{
    int offset = fn->instrs[i].dest.stack_off, size = fn->instrs[i].dest.size;

    for (int j = i + 1; j < fn->instr_count; j++) {
        const IRInstr *ins = &fn->instrs[j];
        switch (ins->op) {
        case IR_LABEL: case IR_JMP: case IR_JZ: case IR_JNZ:
        case IR_RET: case IR_RET_VOID:
            return false;
        case IR_STORE_VAR:
            if (ins->dest.stack_off <= offset &&
                ins->dest.stack_off + ins->dest.size >= offset + size)
                return true;
            break;
        default:
            if (may_read_slot(ins, escape_base, offset, size)) return false;
        }
    }
    return false;
}

static void dse_func(IRFunc *fn)
{
    int escape_base = opt_escape_base(fn);

    /* Collect what is read: single slots byte by byte, and the lowest base
     * from which on anything may be read */
    int read_base = escape_base, lowest = 0;
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        read_base = AXIS_MIN(read_base, opt_read_base(ins, escape_base));
        if (ins->op == IR_LOAD_VAR) lowest = AXIS_MIN(lowest, ins->src1.stack_off);
    }
    bool *is_read = (bool *)xcalloc((size_t)-lowest + 1, sizeof(bool));
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op != IR_LOAD_VAR) continue;
        for (int b = 0; b < ins->src1.size; b++)
            if (ins->src1.stack_off + b < 0)
                is_read[-(ins->src1.stack_off + b)] = true;
    }

    int w = 0;
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_STORE_VAR) {
            int  offset = ins->dest.stack_off, size = ins->dest.size;
            bool needed = offset + size > read_base || offset + size > 0;
            for (int b = 0; b < size && !needed; b++)
                needed = offset + b >= lowest && is_read[-(offset + b)];
            /* Compacting moves instructions up, so everything after i is
             * still in place */
            if (!needed || store_is_overwritten(fn, i, escape_base)) continue;
        }
        fn->instrs[w++] = fn->instrs[i];
    }
    fn->instr_count = w;
    free(is_read);
}

void opt_dead_store(IRProgram *ir)
{
    for (int i = 0; i < ir->func_count; i++)
        dse_func(&ir->funcs[i]);
    if (ir->top_level.instr_count > 0)
        dse_func(&ir->top_level);
}

