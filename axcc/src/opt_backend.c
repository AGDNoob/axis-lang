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

/* One bit per temp */
typedef uint64_t Bits;
static bool bit_get(const Bits *s, int t) { return (s[t >> 6] >> (t & 63)) & 1; }
static void bit_set(Bits *s, int t)       { s[t >> 6] |= (Bits)1 << (t & 63); }

static void extend_interval(int t, int pos, int *starts, int *ends)
{
    if (starts[t] < 0 || pos < starts[t]) starts[t] = pos;
    if (pos > ends[t]) ends[t] = pos;
}

/* Set starts/ends to the first and last position where each temp holds a
 * value that is still needed.  Temps that do not occur keep -1.
 *
 * This is the usual backward analysis over basic blocks: a temp is live at
 * the start of a block if the block reads it before writing it, or if it is
 * live at the end and the block does not write it. */
static void compute_intervals(const IRFunc *fn, int *starts, int *ends)
{
    int n = fn->instr_count, tc = fn->temp_count;
    int words = (tc + 63) / 64;

    /* Split into blocks and find the block of each label */
    int *first = (int *)xmalloc((size_t)(n + 1) * sizeof(int));
    int max_label = func_max_label(fn);
    int *label_block = (int *)xmalloc((size_t)(max_label + 2) * sizeof(int));
    for (int l = 0; l <= max_label; l++) label_block[l] = -1;

    int nb = 0;
    for (int i = 0; i < n; i++) {
        IROpcode op = fn->instrs[i].op;
        IROpcode prev = i > 0 ? fn->instrs[i - 1].op : IR_LABEL;
        if (i == 0 || op == IR_LABEL || prev == IR_JMP || prev == IR_JZ ||
            prev == IR_JNZ || prev == IR_RET || prev == IR_RET_VOID)
            first[nb++] = i;
        if (op == IR_LABEL)
            label_block[fn->instrs[i].dest.label_id] = nb - 1;
    }
    first[nb] = n;

    size_t set = (size_t)nb * (size_t)words;
    Bits *use  = (Bits *)xcalloc(set + 1, sizeof(Bits));  /* read before written */
    Bits *def  = (Bits *)xcalloc(set + 1, sizeof(Bits));  /* written */
    Bits *in   = (Bits *)xcalloc(set + 1, sizeof(Bits));
    Bits *out  = (Bits *)xcalloc(set + 1, sizeof(Bits));

    for (int b = 0; b < nb; b++) {
        Bits *u = use + (size_t)b * words, *d = def + (size_t)b * words;
        for (int i = first[b]; i < first[b + 1]; i++) {
            const IRInstr *ins = &fn->instrs[i];
            const IROper *src[] = { &ins->src1, &ins->src2,
                                    ir_reads_dest(ins->op) ? &ins->dest : NULL };
            for (int k = 0; k < 3; k++) {
                if (!src[k] || src[k]->kind != OPER_TEMP) continue;
                extend_interval(src[k]->temp_id, i, starts, ends);
                if (!bit_get(d, src[k]->temp_id)) bit_set(u, src[k]->temp_id);
            }
            if (ins->dest.kind == OPER_TEMP) {
                extend_interval(ins->dest.temp_id, i, starts, ends);
                if (ir_defines(ins, ins->dest.temp_id))
                    bit_set(d, ins->dest.temp_id);
            }
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (int b = nb - 1; b >= 0; b--) {
            const IRInstr *last = &fn->instrs[first[b + 1] - 1];
            int succ[2] = { -1, -1 };
            if (last->op == IR_JMP || last->op == IR_JZ || last->op == IR_JNZ)
                succ[0] = label_block[last->dest.label_id];
            if (last->op != IR_JMP && last->op != IR_RET &&
                last->op != IR_RET_VOID && b + 1 < nb)
                succ[1] = b + 1;

            size_t at = (size_t)b * words;
            for (int w = 0; w < words; w++) {
                Bits o = 0;
                for (int k = 0; k < 2; k++)
                    if (succ[k] >= 0) o |= in[(size_t)succ[k] * words + w];
                Bits i = use[at + w] | (o & ~def[at + w]);
                if (o != out[at + w] || i != in[at + w]) changed = true;
                out[at + w] = o;
                in[at + w]  = i;
            }
        }
    }

    for (int b = 0; b < nb; b++) {
        size_t at = (size_t)b * words;
        for (int t = 0; t < tc; t++) {
            if (bit_get(in + at, t))
                extend_interval(t, first[b], starts, ends);
            if (bit_get(out + at, t))
                extend_interval(t, first[b + 1] - 1, starts, ends);
        }
    }

    free(first);
    free(label_block);
    free(use);
    free(def);
    free(in);
    free(out);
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

    compute_intervals(fn, starts, ends);

    /* Determine which temps cross a CALL */
    for (int i = 0; i < fn->instr_count; i++) {
        if (ir_is_call(fn->instrs[i].op)) {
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

                /* Replace in active list */
                active[spill_idx].temp_id = cur->temp_id;
                active[spill_idx].end     = cur->end;
                /* phys stays the same */
            } else {
                /* No register to steal – spill current */
                ra->temp_reg[cur->temp_id] = REG_SPILLED;
            }
        }
    }

    free(starts);
    free(ends);
    free(crosses_call);
    free(intervals);
    free(active);
}
