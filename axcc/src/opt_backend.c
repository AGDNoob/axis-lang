#include "axis_opt.h"
#include <string.h>
#include <stdlib.h>

/* ═════════════════════════════════════════════════════════════
 * Register Allocation – Linear Scan
 *
 * 1. Compute liveness intervals [first_def, last_use] for each temp.
 * 2. Sort intervals by start point.
 * 3. Walk intervals, assigning from a pool of physical registers.
 *    When the pool is empty, spill the interval that ends latest.
 *
 * Register pool (for Windows x64):
 *   Callee-saved (preferred – survive across calls):
 *     RBX(3), RSI(6), RDI(7), R12(12), R13(13), R14(14), R15(15)
 *   Caller-saved scratch (only useful between calls):
 *     R10(10), R11(11)
 *
 * RAX, RCX, RDX, R8, R9 are reserved for:
 *   - return values (RAX)
 *   - calling convention arguments (RCX, RDX, R8, R9)
 *   - scratch within individual instruction patterns
 *
 * RSP is the stack pointer – never allocatable.
 * RBP is callee-saved and available (frame-pointer-omit mode).
 * ═════════════════════════════════════════════════════════════ */

/* Allocatable register pool ordered by preference */
static const int reg_pool[] = {
    3,   /* RBX  – callee-saved */
    6,   /* RSI  – callee-saved */
    7,   /* RDI  – callee-saved */
    5,   /* RBP  – callee-saved (frame-pointer omitted) */
    12,  /* R12  – callee-saved */
    13,  /* R13  – callee-saved */
    14,  /* R14  – callee-saved */
    15,  /* R15  – callee-saved */
    10,  /* R10  – caller-saved */
    11,  /* R11  – caller-saved */
};

#define REG_POOL_SIZE ((int)(sizeof(reg_pool) / sizeof(reg_pool[0])))

/* Callee-saved register set (must be pushed/popped in prologue/epilogue) */
static bool is_callee_saved(int phys)
{
    return phys == 3 || phys == 5 || phys == 6 || phys == 7 ||
           (phys >= 12 && phys <= 15);
}

/* Caller-saved registers that get clobbered by CALLs */
static bool is_caller_saved_alloc(int phys)
{
    return phys == 10 || phys == 11;
}

typedef struct {
    int temp_id;
    int start;      /* first instruction index */
    int end;        /* last instruction index */
} LiveInterval;

/* Scan an operand and update interval bounds */
static void scan_oper(const IROper *op, int pos, int *starts, int *ends, int tc)
{
    if (op->kind == OPER_TEMP && op->temp_id >= 0 && op->temp_id < tc) {
        int id = op->temp_id;
        if (starts[id] < 0 || pos < starts[id]) starts[id] = pos;
        if (pos > ends[id]) ends[id] = pos;
    }
}

void opt_regalloc(RegAlloc *ra, const IRFunc *fn, Arena *arena)
{
    int tc = fn->temp_count;
    memset(ra, 0, sizeof(*ra));
    ra->temp_count = tc;

    if (tc <= 0) {
        ra->temp_reg = NULL;
        return;
    }

    /* Allocate result array */
    ra->temp_reg = (int *)arena_alloc(arena, (size_t)tc * sizeof(int));
    for (int i = 0; i < tc; i++)
        ra->temp_reg[i] = REG_SPILLED;

    /* ── Step 1: Compute liveness intervals ─────────────── */
    int *starts = (int *)xmalloc((size_t)tc * sizeof(int));
    int *ends   = (int *)xmalloc((size_t)tc * sizeof(int));
    for (int i = 0; i < tc; i++) {
        starts[i] = -1;
        ends[i]   = -1;
    }

    /* Track which temps are live across a CALL instruction */
    bool *crosses_call = (bool *)xcalloc((size_t)tc, sizeof(bool));

    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        scan_oper(&ins->dest, i, starts, ends, tc);
        scan_oper(&ins->src1, i, starts, ends, tc);
        scan_oper(&ins->src2, i, starts, ends, tc);
    }

    /* ── Step 1b: Extend intervals for loop back-edges ──── *
     *                                                        *
     * A backward jump (IR_JMP/IR_JZ/IR_JNZ targeting a label *
     * at a lower instruction index) creates a loop.  Any temp *
     * whose interval intersects the loop range [label, jump]  *
     * must have its interval extended to cover the entire loop *
     * so the register stays allocated across iterations.       *
     * Repeat until no more extensions (handles nested loops).  */

    /* Build label_id → instruction index map */
    int max_label = 0;
    for (int i = 0; i < fn->instr_count; i++) {
        if (fn->instrs[i].op == IR_LABEL) {
            int lid = fn->instrs[i].dest.label_id;
            if (lid > max_label) max_label = lid;
        }
    }
    int *label_pos = (int *)xmalloc((size_t)(max_label + 1) * sizeof(int));
    for (int i = 0; i <= max_label; i++) label_pos[i] = -1;
    for (int i = 0; i < fn->instr_count; i++) {
        if (fn->instrs[i].op == IR_LABEL)
            label_pos[fn->instrs[i].dest.label_id] = i;
    }

    /* Iteratively extend intervals across loop back-edges */
    bool changed = true;
    while (changed) {
        changed = false;
        for (int i = 0; i < fn->instr_count; i++) {
            const IRInstr *ins = &fn->instrs[i];
            int target = -1;
            if (ins->op == IR_JMP || ins->op == IR_JZ || ins->op == IR_JNZ) {
                int lid = ins->dest.label_id;
                if (lid >= 0 && lid <= max_label)
                    target = label_pos[lid];
            }
            if (target < 0 || target >= i) continue; /* not a back-edge */

            /* Loop range: [target, i] */
            int loop_start = target;
            int loop_end   = i;

            for (int t = 0; t < tc; t++) {
                if (starts[t] < 0) continue; /* unused temp */
                /* Does this temp's interval overlap [loop_start, loop_end]? */
                if (starts[t] <= loop_end && ends[t] >= loop_start) {
                    /* Check if temp is loop-local (defined before first
                     * use inside the loop body).  Such temps get a fresh
                     * value each iteration and do not need their interval
                     * extended across the back-edge. */
                    int first_def_in_loop = -1;
                    int first_use_in_loop = -1;
                    for (int p = loop_start; p <= loop_end; p++) {
                        const IRInstr *li = &fn->instrs[p];
                        if (first_def_in_loop < 0 &&
                            li->dest.kind == OPER_TEMP &&
                            li->dest.temp_id == t)
                            first_def_in_loop = p;
                        if (first_use_in_loop < 0 &&
                            ((li->src1.kind == OPER_TEMP &&
                              li->src1.temp_id == t) ||
                             (li->src2.kind == OPER_TEMP &&
                              li->src2.temp_id == t)))
                            first_use_in_loop = p;
                        if (first_def_in_loop >= 0 &&
                            first_use_in_loop >= 0)
                            break;
                    }
                    /* Loop-local: def strictly before any use in loop */
                    if (first_def_in_loop >= 0 &&
                        (first_use_in_loop < 0 ||
                         first_def_in_loop < first_use_in_loop))
                        continue;

                    /* Extend to cover the full loop range */
                    if (starts[t] > loop_start) {
                        starts[t] = loop_start;
                        changed = true;
                    }
                    if (ends[t] < loop_end) {
                        ends[t] = loop_end;
                        changed = true;
                    }
                }
            }
        }
    }

    free(label_pos);

    /* Determine which temps cross a CALL */
    for (int i = 0; i < fn->instr_count; i++) {
        if (fn->instrs[i].op == IR_CALL || fn->instrs[i].op == IR_WRITE ||
            fn->instrs[i].op == IR_READ || fn->instrs[i].op == IR_MEMCPY ||
            fn->instrs[i].op == IR_SYSCALL ||
            fn->instrs[i].op == IR_STR_CONCAT || fn->instrs[i].op == IR_STR_EQ) {
            /* Any temp whose interval spans this call crosses it */
            for (int t = 0; t < tc; t++) {
                if (starts[t] >= 0 && starts[t] < i && ends[t] > i)
                    crosses_call[t] = true;
            }
        }
    }

    /* Build sorted interval list (only temps that are actually used) */
    LiveInterval *intervals = (LiveInterval *)xcalloc((size_t)tc, sizeof(LiveInterval));
    int nintervals = 0;
    for (int i = 0; i < tc; i++) {
        if (starts[i] >= 0) {
            intervals[nintervals].temp_id = i;
            intervals[nintervals].start   = starts[i];
            intervals[nintervals].end     = ends[i];
            nintervals++;
        }
    }

    /* Sort by start point (insertion sort – typically small) */
    for (int i = 1; i < nintervals; i++) {
        LiveInterval tmp = intervals[i];
        int j = i - 1;
        while (j >= 0 && intervals[j].start > tmp.start) {
            intervals[j + 1] = intervals[j];
            j--;
        }
        intervals[j + 1] = tmp;
    }

    /* ── Step 2: Linear scan allocation ─────────────────── */

    /* Active list: intervals currently occupying a register */
    typedef struct { int temp_id; int end; int phys; } Active;
    Active *active = (Active *)xmalloc((size_t)tc * sizeof(Active));
    int nactive = 0;

    /* Free register pool – use a simple boolean array */
    bool reg_free[16];
    memset(reg_free, 0, sizeof(reg_free));
    for (int i = 0; i < REG_POOL_SIZE; i++)
        reg_free[reg_pool[i]] = true;

    for (int i = 0; i < nintervals; i++) {
        LiveInterval *cur = &intervals[i];

        /* Expire old intervals whose end < cur->start */
        int w = 0;
        for (int j = 0; j < nactive; j++) {
            if (active[j].end < cur->start) {
                /* Return register to pool */
                reg_free[active[j].phys] = true;
            } else {
                active[w++] = active[j];
            }
        }
        nactive = w;

        /* Try to allocate a register */
        int assigned = -1;

        if (crosses_call[cur->temp_id]) {
            /* Must use callee-saved register (survives calls) */
            for (int r = 0; r < REG_POOL_SIZE; r++) {
                int phys = reg_pool[r];
                if (reg_free[phys] && is_callee_saved(phys)) {
                    assigned = phys;
                    break;
                }
            }
        } else {
            /* Prefer caller-saved first (avoids push/pop overhead) */
            for (int r = 0; r < REG_POOL_SIZE; r++) {
                int phys = reg_pool[r];
                if (reg_free[phys] && is_caller_saved_alloc(phys)) {
                    assigned = phys;
                    break;
                }
            }
            if (assigned < 0) {
                /* Fall back to callee-saved */
                for (int r = 0; r < REG_POOL_SIZE; r++) {
                    int phys = reg_pool[r];
                    if (reg_free[phys]) {
                        assigned = phys;
                        break;
                    }
                }
            }
        }

        if (assigned >= 0) {
            /* Assign register */
            reg_free[assigned] = false;
            ra->temp_reg[cur->temp_id] = assigned;
            if (is_callee_saved(assigned))
                ra->callee_used[assigned] = true;

            /* Add to active list (sorted by end point for fast expire) */
            int pos = nactive;
            for (int j = nactive - 1; j >= 0; j--) {
                if (active[j].end > cur->end) {
                    active[j + 1] = active[j];
                    pos = j;
                } else break;
            }
            active[pos].temp_id = cur->temp_id;
            active[pos].end     = cur->end;
            active[pos].phys    = assigned;
            nactive++;
        } else {
            /* Spill: no register available.
             * Try to spill the active interval that ends latest
             * (if it ends later than current, it's better to spill that one). */
            int spill_idx = -1;
            int latest_end = cur->end;
            for (int j = 0; j < nactive; j++) {
                if (active[j].end > latest_end) {
                    /* Only spill if the active reg is compatible */
                    if (crosses_call[cur->temp_id] &&
                        !is_callee_saved(active[j].phys))
                        continue;  /* can't steal a caller-saved for a call-crossing temp */
                    spill_idx = j;
                    latest_end = active[j].end;
                }
            }

            if (spill_idx >= 0) {
                /* Steal register from the longer-lived interval */
                int stolen_phys = active[spill_idx].phys;
                int stolen_temp = active[spill_idx].temp_id;

                ra->temp_reg[stolen_temp] = REG_SPILLED;
                ra->temp_reg[cur->temp_id] = stolen_phys;
                ra->spill_count++;

                /* Replace in active list */
                active[spill_idx].temp_id = cur->temp_id;
                active[spill_idx].end     = cur->end;
                /* phys stays the same */
            } else {
                /* No register to steal – spill current */
                ra->temp_reg[cur->temp_id] = REG_SPILLED;
                ra->spill_count++;
            }
        }
    }

    free(starts);
    free(ends);
    free(crosses_call);
    free(intervals);
    free(active);
}
