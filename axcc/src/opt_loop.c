#include "axis_opt.h"
#include <string.h>
#include <stdlib.h>

/* Does the opcode only compute a value from its operands? */
bool is_pure_op(IROpcode op)
{
    switch (op) {
    case IR_MOV: case IR_LOAD_IMM: case IR_LOAD_STR:
    case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
    case IR_NEG: case IR_BIT_AND: case IR_BIT_OR: case IR_BIT_XOR:
    case IR_SHL: case IR_SHR:
    case IR_CMP_EQ: case IR_CMP_NE: case IR_CMP_LT: case IR_CMP_LE:
    case IR_CMP_GT: case IR_CMP_GE:
    case IR_LOG_NOT: case IR_LEA: case IR_CMOV:
    case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
        return true;
    default:
        return false;
    }
}

/* ═════════════════════════════════════════════════════════════
 * Loop Inversion
 *
 * Transforms top-test loops into bottom-test form:
 *   LABEL top → [cond] → JZ/JNZ exit → [body] → JMP top → LABEL exit
 * becomes:
 *   [cond_guard] → JZ/JNZ exit → LABEL top → [body] → [cond] → inverted_branch top → LABEL exit
 *
 * This eliminates the unconditional JMP from the hot loop.
 * ═════════════════════════════════════════════════════════════ */

static void loop_invert_func(IRFunc *fn)
{
    if (fn->instr_count < 4) return;

    int max_label = func_max_label(fn);
    if (max_label < 0) return;

    int label_cap = max_label + 2;
    int *label_pos = (int *)xmalloc((size_t)label_cap * sizeof(int));
    for (int i = 0; i <= max_label; i++) label_pos[i] = -1;
    for (int i = 0; i < fn->instr_count; i++) {
        if (fn->instrs[i].op == IR_LABEL)
            label_pos[fn->instrs[i].dest.label_id] = i;
    }

    bool changed = true;
    while (changed) {
        changed = false;

        /* Rebuild label_pos after each transformation */
        if (max_label + 2 > label_cap) {
            label_cap = max_label + 2;
            label_pos = (int *)xrealloc(label_pos, (size_t)label_cap * sizeof(int));
        }
        for (int i = 0; i <= max_label; i++) label_pos[i] = -1;
        for (int i = 0; i < fn->instr_count; i++) {
            if (fn->instrs[i].op == IR_LABEL) {
                int lid = fn->instrs[i].dest.label_id;
                if (lid >= 0 && lid <= max_label)
                    label_pos[lid] = i;
            }
        }

        for (int i = fn->instr_count - 1; i >= 0; i--) {
            /* Find unconditional back-edge: JMP to earlier label */
            if (fn->instrs[i].op != IR_JMP) continue;
            int target_lid = fn->instrs[i].dest.label_id;
            if (target_lid < 0 || target_lid > max_label) continue;
            int header = label_pos[target_lid];
            if (header < 0 || header >= i) continue;

            /* Find condition block: instrs from header+1 to first JZ/JNZ */
            int cond_start = header + 1;
            int cond_branch = -1;
            for (int j = cond_start; j < i; j++) {
                if (fn->instrs[j].op == IR_JZ || fn->instrs[j].op == IR_JNZ) {
                    cond_branch = j;
                    break;
                }
                /* If we hit a label or unconditional jump before
                 * finding the condition branch, this isn't a simple loop */
                if (fn->instrs[j].op == IR_LABEL || fn->instrs[j].op == IR_JMP)
                    break;
            }
            if (cond_branch < 0) continue;

            /* Only invert top-tested loops with JZ exit branch.
             * JNZ means "continue" (not "exit"), e.g. outer-latch jnz L0
             * which is not a loop header pattern we can safely invert. */
            if (fn->instrs[cond_branch].op != IR_JZ) continue;

            int exit_lid = fn->instrs[cond_branch].dest.label_id;

            /* Exit label must be OUTSIDE the loop body [header..i].
             * If it is inside (e.g. a 'when' conditional in a repeat loop),
             * this is not a while-loop pattern — skip it. */
            if (exit_lid >= 0 && exit_lid <= max_label) {
                int exit_pos = label_pos[exit_lid];
                if (exit_pos >= header && exit_pos <= i) continue;
            }

            /* Check if exit label is directly after the back-edge JMP */
            bool need_exit_jmp = true;
            if (i + 1 < fn->instr_count && fn->instrs[i + 1].op == IR_LABEL
                && fn->instrs[i + 1].dest.label_id == exit_lid)
                need_exit_jmp = false;

            int cond_len = cond_branch - cond_start + 1; /* includes the JZ/JNZ */
            if (cond_len <= 0 || cond_len > 16) continue; /* sanity limit */

            /* ── Build the guard copy of condition instructions ── */
            /* Temps defined in the condition block need fresh IDs in the guard */
            int tremap_cap = fn->temp_count + cond_len;
            int *temp_remap = (int *)xcalloc((size_t)tremap_cap, sizeof(int));
            for (int k = 0; k < tremap_cap; k++) temp_remap[k] = -1;
            for (int j = cond_start; j <= cond_branch; j++) {
                if (fn->instrs[j].dest.kind == OPER_TEMP) {
                    int tid = fn->instrs[j].dest.temp_id;
                    if (tid >= 0 && tid < tremap_cap && temp_remap[tid] < 0)
                        temp_remap[tid] = fn->temp_count++;
                }
            }

            IRInstr *guard = (IRInstr *)xmalloc((size_t)cond_len * sizeof(IRInstr));
            for (int j = 0; j < cond_len; j++) {
                guard[j] = fn->instrs[cond_start + j];
                /* Remap temps */
                if (guard[j].dest.kind == OPER_TEMP) {
                    int tid = guard[j].dest.temp_id;
                    if (tid >= 0 && tid < tremap_cap && temp_remap[tid] >= 0)
                        guard[j].dest.temp_id = temp_remap[tid];
                }
                if (guard[j].src1.kind == OPER_TEMP) {
                    int tid = guard[j].src1.temp_id;
                    if (tid >= 0 && tid < tremap_cap && temp_remap[tid] >= 0)
                        guard[j].src1.temp_id = temp_remap[tid];
                }
                if (guard[j].src2.kind == OPER_TEMP) {
                    int tid = guard[j].src2.temp_id;
                    if (tid >= 0 && tid < tremap_cap && temp_remap[tid] >= 0)
                        guard[j].src2.temp_id = temp_remap[tid];
                }
            }
            /* ── Bridge MOVs: seed original temps for first iteration ──
             * When the condition block defines a temp that the body uses,
             * the guard peels a renamed copy.  On the first iteration the
             * original temp is undefined → emit MOV orig ← guard_copy. */
            int body_start = cond_branch + 1;
            int body_end   = i - 1;
            int body_len   = body_end - body_start + 1;

            struct { int orig, guard, sz; } li_bridge[16];
            int li_bridge_n = 0;

            for (int j = cond_start; j <= cond_branch
                                  && li_bridge_n < 16; j++) {
                if (fn->instrs[j].dest.kind != OPER_TEMP) continue;
                int tid = fn->instrs[j].dest.temp_id;
                if (tid < 0 || tid >= tremap_cap || temp_remap[tid] < 0)
                    continue;
                bool used = false;
                for (int k = body_start; k <= body_end && !used; k++) {
                    if (fn->instrs[k].src1.kind == OPER_TEMP
                        && fn->instrs[k].src1.temp_id == tid)
                        used = true;
                    if (fn->instrs[k].src2.kind == OPER_TEMP
                        && fn->instrs[k].src2.temp_id == tid)
                        used = true;
                }
                if (used) {
                    li_bridge[li_bridge_n].orig  = tid;
                    li_bridge[li_bridge_n].guard = temp_remap[tid];
                    li_bridge[li_bridge_n].sz    = fn->instrs[j].dest.size;
                    li_bridge_n++;
                }
            }

            free(temp_remap);

            /* Check for inner jumps to header (continue/skip) */
            bool has_inner_continue = false;
            for (int j = body_start; j <= body_end; j++) {
                IRInstr *ins = &fn->instrs[j];
                if ((ins->op == IR_JMP || ins->op == IR_JZ || ins->op == IR_JNZ)
                    && ins->dest.label_id == target_lid) {
                    has_inner_continue = true;
                    break;
                }
            }

            /* ── Build the bottom condition (original temps, inverted branch) ── */
            IRInstr *bottom = (IRInstr *)xmalloc((size_t)cond_len * sizeof(IRInstr));
            for (int j = 0; j < cond_len; j++)
                bottom[j] = fn->instrs[cond_start + j];
            /* Invert branch and retarget to loop header */
            IRInstr *bot_branch = &bottom[cond_len - 1];
            bot_branch->op = (bot_branch->op == IR_JZ) ? IR_JNZ : IR_JZ;
            bot_branch->dest.label_id = target_lid; /* jump back to top */

            /* ── Reassemble instruction stream ──
             * Original: [pre] LABEL_top [cond] JZ/JNZ_exit [body] JMP_top [...]
             * New:      [pre] [guard] [bridge] LABEL_top [body] [bottom_cond] inv_branch_top [jmp_exit?] [...]
             */

            int new_count = fn->instr_count + cond_len - 1
                            + li_bridge_n
                            + (need_exit_jmp ? 1 : 0)
                            + (has_inner_continue ? 1 : 0);

            int new_cap = new_count + 4;
            IRInstr *out = (IRInstr *)xmalloc((size_t)new_cap * sizeof(IRInstr));
            int nc = 0;

            /* [pre]: everything before header label */
            for (int j = 0; j < header; j++)
                out[nc++] = fn->instrs[j];

            /* [guard]: duplicated condition with fresh temps */
            memcpy(&out[nc], guard, (size_t)cond_len * sizeof(IRInstr));
            nc += cond_len;

            /* [bridge MOVs]: seed original temps from guard copies */
            for (int b = 0; b < li_bridge_n; b++) {
                memset(&out[nc], 0, sizeof(IRInstr));
                out[nc].op           = IR_MOV;
                out[nc].dest.kind    = OPER_TEMP;
                out[nc].dest.temp_id = li_bridge[b].orig;
                out[nc].dest.size    = li_bridge[b].sz;
                out[nc].src1.kind    = OPER_TEMP;
                out[nc].src1.temp_id = li_bridge[b].guard;
                out[nc].src1.size    = li_bridge[b].sz;
                nc++;
            }

            /* LABEL_top (header label, kept) */
            out[nc++] = fn->instrs[header];

            /* [body]: instructions from after original cond to before JMP */
            if (body_len > 0) {
                memcpy(&out[nc], &fn->instrs[body_start],
                       (size_t)body_len * sizeof(IRInstr));
                /* Retarget inner continues (jumps to header) to latch */
                if (has_inner_continue) {
                    int latch_lid = ++max_label;
                    for (int j = nc; j < nc + body_len; j++) {
                        if ((out[j].op == IR_JMP || out[j].op == IR_JZ
                             || out[j].op == IR_JNZ)
                            && out[j].dest.label_id == target_lid) {
                            out[j].dest.label_id = latch_lid;
                        }
                    }
                    nc += body_len;
                    /* Insert latch label before bottom condition */
                    memset(&out[nc], 0, sizeof(IRInstr));
                    out[nc].op = IR_LABEL;
                    out[nc].dest.kind = OPER_LABEL;
                    out[nc].dest.label_id = latch_lid;
                    nc++;
                } else {
                    nc += body_len;
                }
            }

            /* [bottom condition]: cond instrs + inverted branch */
            memcpy(&out[nc], bottom, (size_t)cond_len * sizeof(IRInstr));
            nc += cond_len;

            /* If exit label not right after JMP, add JMP to exit */
            if (need_exit_jmp) {
                memset(&out[nc], 0, sizeof(IRInstr));
                out[nc].op = IR_JMP;
                out[nc].dest.kind = OPER_LABEL;
                out[nc].dest.label_id = exit_lid;
                out[nc].loc = fn->instrs[i].loc;
                nc++;
            }

            /* Everything after the back-edge JMP */
            for (int j = i + 1; j < fn->instr_count; j++)
                out[nc++] = fn->instrs[j];

            free(guard);
            free(bottom);
            /* Note: fn->instrs may be arena-allocated, so don't free it.
             * The arena will reclaim the memory at program exit. */

            fn->instrs      = out;
            fn->instr_count  = nc;
            fn->instr_cap    = new_cap;

            changed = true;
            break; /* restart scan with updated instruction stream */
        }
    }

    free(label_pos);
}

void opt_loop_invert(IRProgram *ir)
{
    for (int i = 0; i < ir->func_count; i++)
        loop_invert_func(&ir->funcs[i]);
    if (ir->top_level.instr_count > 0)
        loop_invert_func(&ir->top_level);
}
