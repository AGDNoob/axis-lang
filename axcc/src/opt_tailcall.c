/*
 * opt_tailcall.c – Functions that end with a call of themselves.
 */

#include "axis_opt.h"
#include <string.h>
#include <stdlib.h>

/* ═════════════════════════════════════════════════════════════
 * Tail Call Optimization
 *
 * Detects self-recursive tail calls of the form:
 *   IR_ARG 0, v0;  IR_ARG 1, v1; ...  IR_CALL dest, self; IR_RET dest
 * and replaces them with:
 *   STORE_VAR param[0], v0;  STORE_VAR param[1], v1; ...  JMP entry_label
 *
 * An entry label is inserted at the function start on the first
 * transformation so that the back-edge loops to the correct point.
 * ═════════════════════════════════════════════════════════════ */

void opt_tail_call(IRFunc *fn)
{
    if (fn->param_count == 0 && fn->visible_param_count == 0)
        return;  /* nothing to tail-call-optimize without params */

    /* The variables behind the addresses are gone after the tail call */
    if (fn->takes_addresses) return;

    int entry_label = -1;  /* lazily allocated */

    for (int i = 0; i < fn->instr_count; i++) {
        IRInstr *ins = &fn->instrs[i];
        if (ins->op != IR_CALL) continue;
        if (ins->src1.kind != OPER_FUNC) continue;
        if (strcmp(ins->src1.func_name, fn->name) != 0) continue;

        /* Check that next instruction is IR_RET returning the call result */
        if (i + 1 >= fn->instr_count) continue;
        IRInstr *ret = &fn->instrs[i + 1];
        if (ret->op != IR_RET) continue;
        if (ret->src1.kind != OPER_TEMP ||
            ins->dest.kind != OPER_TEMP ||
            ret->src1.temp_id != ins->dest.temp_id)
            continue;

        int nargs = (int)ins->src2.imm;
        if (nargs != fn->visible_param_count) continue;

        /* Collect preceding IR_ARG instructions */
        int arg_start = i - nargs;
        if (arg_start < 0) continue;
        bool args_ok = true;
        for (int a = arg_start; a < i; a++) {
            if (fn->instrs[a].op != IR_ARG) { args_ok = false; break; }
        }
        if (!args_ok) continue;

        /* Lazily insert entry label at function start */
        if (entry_label < 0) {
            entry_label = func_max_label(fn) + 1;

            /* Make room for label instruction.  The old array belongs to the
             * arena, so it can neither be resized nor freed. */
            int new_count = fn->instr_count + 1;
            IRInstr *instrs = (IRInstr *)xmalloc((size_t)new_count * sizeof(IRInstr));
            memcpy(&instrs[1], fn->instrs,
                   (size_t)fn->instr_count * sizeof(IRInstr));
            fn->instrs = instrs;
            fn->instr_count = fn->instr_cap = new_count;

            memset(&fn->instrs[0], 0, sizeof(IRInstr));
            fn->instrs[0].op = IR_LABEL;
            fn->instrs[0].dest.kind = OPER_LABEL;
            fn->instrs[0].dest.label_id = entry_label;

            /* Adjust indices */
            i++;
            arg_start++;
            ins = &fn->instrs[i];  /* refresh after realloc+memmove */
        }

        /* Replace IR_ARG instructions with STORE_VAR to param slots */
        for (int a = arg_start; a < i; a++) {
            IRInstr *ai = &fn->instrs[a];
            int arg_idx = (int)ai->dest.imm;
            if (arg_idx < fn->param_count) {
                IROper src = ai->src1;
                memset(ai, 0, sizeof(IRInstr));
                ai->op = IR_STORE_VAR;
                ai->dest.kind = OPER_STACK;
                ai->dest.stack_off = fn->param_info[arg_idx].offset;
                ai->dest.size = fn->param_info[arg_idx].size;
                ai->src1 = src;
            } else {
                ai->op = IR_NOP;
            }
        }

        /* Replace IR_CALL with JMP to entry label */
        memset(ins, 0, sizeof(IRInstr));
        ins->op = IR_JMP;
        ins->dest.kind = OPER_LABEL;
        ins->dest.label_id = entry_label;

        /* Replace IR_RET with NOP */
        fn->instrs[i + 1].op = IR_NOP;
    }
}
