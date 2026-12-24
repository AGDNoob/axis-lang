#include "axis_opt.h"
#include <limits.h>
#include <string.h>
#include <stdlib.h>

/* ═════════════════════════════════════════════════════════════
 * What an instruction can do to stack slots
 *
 * Scalars are accessed with LOAD_VAR/STORE_VAR, and so are array elements and
 * fields at a known offset.  An indexed access or an address taken with LEA
 * can reach everything from its base upwards: the IR does not say where the
 * array or field ends.
 * ═════════════════════════════════════════════════════════════ */

#define NOTHING INT_MAX     /* no slot starts this high */

int opt_escape_base(const IRFunc *fn)
{
    int base = NOTHING;
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_LEA && ins->src1.kind == OPER_STACK &&
            ins->src1.stack_off < base)
            base = ins->src1.stack_off;
    }
    return base;
}

int opt_write_base(const IRInstr *ins, int escape_base)
{
    switch (ins->op) {
    case IR_CALL:
        return escape_base;
    case IR_INDEX_STORE: case IR_FIELD_STORE:
    case IR_STORE_IND: case IR_MEMCPY:
        return ins->dest.kind == OPER_STACK ? ins->dest.stack_off : escape_base;
    default:
        return NOTHING;
    }
}

int opt_read_base(const IRInstr *ins, int escape_base)
{
    switch (ins->op) {
    case IR_LOAD_VAR: case IR_STORE_VAR: case IR_LEA:
        return NOTHING;
    case IR_CALL: case IR_MEMCPY:
        return escape_base;
    case IR_INDEX_LOAD: case IR_FIELD_LOAD:
        return ins->src1.kind == OPER_STACK ? ins->src1.stack_off : escape_base;
    default:
        return NOTHING;
    }
}

/* ═════════════════════════════════════════════════════════════
 * Load-Store Elimination
 *
 * Remembers which temp holds the value of a stack slot, and turns a
 * LOAD_VAR of that slot into a MOV from the temp.
 *
 * What is known about a slot is forgotten
 *   - when the slot, or anything overlapping it, may be written
 *   - when the temp gets a new value
 *   - at a label, because other paths lead there.  Only slots that are
 *     never written keep their temp, if it was loaded before the first
 *     label and is not changed later.
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    int  offset;
    int  size;
    int  temp_id;
    bool permanent;     /* valid in the whole function from here on */
} SlotValue;

static void forget_range(SlotValue *known, int *count, int start, int end)
{
    int w = 0;
    for (int c = 0; c < *count; c++)
        if (known[c].offset + known[c].size <= start || known[c].offset >= end)
            known[w++] = known[c];
    *count = w;
}

static void forget_temp(SlotValue *known, int *count, int temp)
{
    int w = 0;
    for (int c = 0; c < *count; c++)
        if (known[c].temp_id != temp) known[w++] = known[c];
    *count = w;
}

/* Is the slot written anywhere in the function? */
static bool slot_is_written(const IRFunc *fn, int escape_base, int offset, int size)
{
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (offset + size > opt_write_base(ins, escape_base)) return true;
        if (ins->op == IR_STORE_VAR &&
            ins->dest.stack_off < offset + size &&
            offset < ins->dest.stack_off + ins->dest.size)
            return true;
    }
    return false;
}

static void loadstore_elim_func(IRFunc *fn)
{
    if (fn->instr_count == 0) return;

    int escape_base = opt_escape_base(fn);
    int *def_count  = opt_count_defs(fn);

    /* At most one new entry per instruction */
    SlotValue *known = (SlotValue *)xmalloc((size_t)(fn->instr_count + 1) *
                                            sizeof(SlotValue));
    int  count = 0;
    bool in_entry = true;           /* before the first label? */

    for (int i = 0; i < fn->instr_count; i++) {
        IRInstr *ins = &fn->instrs[i];

        if (ins->op == IR_LABEL) {
            in_entry = false;
            int w = 0;
            for (int c = 0; c < count; c++)
                if (known[c].permanent) known[w++] = known[c];
            count = w;
            continue;
        }

        int written = opt_write_base(ins, escape_base);
        if (written != NOTHING) forget_range(known, &count, written, NOTHING);

        if (ins->op == IR_STORE_VAR) {
            int off = ins->dest.stack_off, size = ins->dest.size;
            forget_range(known, &count, off, off + size);
            /* A wider temp may hold more than what is stored */
            if (ins->src1.kind == OPER_TEMP && ins->src1.size == size)
                known[count++] = (SlotValue){ off, size, ins->src1.temp_id, false };
            continue;
        }

        if (ins->op != IR_LOAD_VAR || ins->dest.kind != OPER_TEMP) {
            if (ins->dest.kind == OPER_TEMP && ir_defines(ins, ins->dest.temp_id))
                forget_temp(known, &count, ins->dest.temp_id);
            continue;
        }

        int  off = ins->src1.stack_off, size = ins->src1.size;
        int  dest = ins->dest.temp_id, hit = -1;
        for (int c = 0; c < count; c++)
            if (known[c].offset == off && known[c].size == size) hit = c;

        if (hit >= 0) {
            ins->op    = IR_MOV;
            ins->src1  = (IROper){ .kind = OPER_TEMP, .size = ins->dest.size,
                                   .temp_id = known[hit].temp_id };
            ins->extra = 0;
            if (known[hit].temp_id != dest) forget_temp(known, &count, dest);
        } else {
            forget_temp(known, &count, dest);
            forget_range(known, &count, off, off + size);
            bool permanent = in_entry && def_count[dest] == 1 &&
                             !slot_is_written(fn, escape_base, off, size);
            known[count++] = (SlotValue){ off, size, dest, permanent };
        }
    }

    free(known);
    free(def_count);
}

void opt_loadstore_elim(IRProgram *ir)
{
    for (int i = 0; i < ir->func_count; i++)
        loadstore_elim_func(&ir->funcs[i]);

    if (ir->top_level.instr_count > 0)
        loadstore_elim_func(&ir->top_level);
}

/* ═════════════════════════════════════════════════════════════
 * Peephole Optimizations
 *
 * IR-level algebraic simplifications and identity elimination:
 *   • x + 0, x - 0, x * 1, x / 1       → MOV (identity)
 *   • x * 0, x & 0                       → LOAD_IMM 0
 *   • x | 0, x ^ 0, x << 0, x >> 0      → MOV (identity)
 *   • x & -1                             → MOV (identity)
 *   • x | -1                             → LOAD_IMM -1
 *   • x - x, x ^ x                       → LOAD_IMM 0
 *   • x + x                              → SHL x, 1
 *   • MOV x, x (self-move)               → NOP
 * ═════════════════════════════════════════════════════════════ */

/* Convert instruction to MOV dest = src1 (preserving dest) */
static void make_mov(IRInstr *ins)
{
    ins->op = IR_MOV;
    ins->src2 = (IROper){0};
}

/* Convert instruction to LOAD_IMM dest = val */
static void make_load_imm(IRInstr *ins, int64_t val)
{
    ins->op = IR_LOAD_IMM;
    ins->src1.kind = OPER_IMM;
    ins->src1.imm  = val;
    ins->src2 = (IROper){0};
}

static bool peephole_identity(IRInstr *ins)
{
    /* ── src2 is immediate 0 ──────────────────────────── */
    if (ins->src2.kind == OPER_IMM && ins->src2.imm == 0) {
        switch (ins->op) {
        case IR_ADD: case IR_SUB: case IR_BIT_OR: case IR_BIT_XOR:
        case IR_SHL: case IR_SHR:
            make_mov(ins); return true;
        case IR_MUL: case IR_BIT_AND:
            make_load_imm(ins, 0); return true;
        default: break;
        }
    }

    /* ── src1 is immediate 0 (commutative ops) ───────── */
    if (ins->src1.kind == OPER_IMM && ins->src1.imm == 0) {
        switch (ins->op) {
        case IR_ADD: case IR_BIT_OR: case IR_BIT_XOR:
            ins->src1 = ins->src2;
            make_mov(ins); return true;
        case IR_MUL: case IR_BIT_AND:
            make_load_imm(ins, 0); return true;
        default: break;
        }
    }

    /* ── src2 is immediate 1 ──────────────────────────── */
    if (ins->src2.kind == OPER_IMM && ins->src2.imm == 1) {
        switch (ins->op) {
        case IR_MUL: case IR_DIV:
            make_mov(ins); return true;
        case IR_MOD:
            make_load_imm(ins, 0); return true;
        default: break;
        }
    }

    /* ── src1 is immediate 1 (commutative MUL) ────────── */
    if (ins->src1.kind == OPER_IMM && ins->src1.imm == 1) {
        if (ins->op == IR_MUL) {
            ins->src1 = ins->src2;
            make_mov(ins); return true;
        }
    }

    /* ── src2 is immediate -1 (all bits set) ─────────── */
    if (ins->src2.kind == OPER_IMM && ins->src2.imm == -1) {
        switch (ins->op) {
        case IR_BIT_AND:
            make_mov(ins); return true;
        case IR_BIT_OR:
            make_load_imm(ins, -1); return true;
        case IR_MUL:
            ins->op = IR_NEG;
            ins->src2 = (IROper){0};
            return true;
        default: break;
        }
    }

    /* ── src1 is immediate -1 (commutative MUL) ──────── */
    if (ins->src1.kind == OPER_IMM && ins->src1.imm == -1) {
        if (ins->op == IR_MUL) {
            ins->src1 = ins->src2;
            ins->op = IR_NEG;
            ins->src2 = (IROper){0};
            return true;
        }
    }

    /* ── Same temp on both sources ────────────────────── */
    if (ins->src1.kind == OPER_TEMP && ins->src2.kind == OPER_TEMP &&
        ins->src1.temp_id == ins->src2.temp_id) {
        switch (ins->op) {
        case IR_SUB: case IR_BIT_XOR:
            make_load_imm(ins, 0); return true;
        case IR_ADD:
            ins->op = IR_SHL;
            ins->src2.kind = OPER_IMM;
            ins->src2.imm  = 1;
            return true;
        case IR_BIT_AND: case IR_BIT_OR:
            make_mov(ins); return true;
        default: break;
        }
    }

    /* ── Self-MOV → NOP ───────────────────────────────── */
    if (ins->op == IR_MOV &&
        ins->dest.kind == OPER_TEMP && ins->src1.kind == OPER_TEMP &&
        ins->dest.temp_id == ins->src1.temp_id) {
        ins->op = IR_NOP;
        return true;
    }

    return false;
}

static void peephole_func(IRFunc *fn)
{
    bool changed = true;
    int iter = 0;
    while (changed && iter++ < 8) {
        changed = false;
        for (int i = 0; i < fn->instr_count; i++) {
            if (peephole_identity(&fn->instrs[i]))
                changed = true;
        }
        /* Compact out NOPs */
        int w = 0;
        for (int i = 0; i < fn->instr_count; i++) {
            if (fn->instrs[i].op != IR_NOP) {
                if (w != i) fn->instrs[w] = fn->instrs[i];
                w++;
            }
        }
        fn->instr_count = w;
    }
}

void opt_peephole(IRProgram *ir)
{
    for (int i = 0; i < ir->func_count; i++)
        peephole_func(&ir->funcs[i]);
    if (ir->top_level.instr_count > 0)
        peephole_func(&ir->top_level);
}

/* ═════════════════════════════════════════════════════════════
 * Copy Propagation
 *
 * When a temp has exactly one definition, and that definition is
 * a MOV from another single-definition temp, replace all uses of
 * the destination with the source and eliminate the MOV.
 * ═════════════════════════════════════════════════════════════ */

static void copyprop_func(IRFunc *fn)
{
    int tc = fn->temp_count;
    if (tc <= 0) return;

    bool changed = true;
    int cp_iter = 0;
    while (changed && cp_iter++ < 100) {
        changed = false;

        /* Count definitions per temp and track MOV-from-temp sources */
        int *def_count = (int *)xcalloc((size_t)tc, sizeof(int));
        int *mov_src   = (int *)xmalloc((size_t)tc * sizeof(int));
        for (int i = 0; i < tc; i++) mov_src[i] = -1;

        for (int i = 0; i < fn->instr_count; i++) {
            IRInstr *ins = &fn->instrs[i];
            if (ins->dest.kind == OPER_TEMP) {
                int id = ins->dest.temp_id;
                if (id >= 0 && id < tc) {
                    def_count[id]++;
                    if (ins->op == IR_MOV && ins->src1.kind == OPER_TEMP &&
                        ins->src1.temp_id >= 0 && ins->src1.temp_id < tc)
                        mov_src[id] = ins->src1.temp_id;
                    else
                        mov_src[id] = -1;
                }
            }
        }

        for (int t = 0; t < tc; t++) {
            if (def_count[t] != 1 || mov_src[t] < 0) continue;
            int src = mov_src[t];
            if (def_count[src] != 1) continue;

            /* Replace all uses of t with src */
            for (int i = 0; i < fn->instr_count; i++) {
                IRInstr *ins = &fn->instrs[i];
                /* Skip the defining MOV itself */
                if (ins->op == IR_MOV && ins->dest.kind == OPER_TEMP &&
                    ins->dest.temp_id == t)
                    continue;
                if (ins->src1.kind == OPER_TEMP && ins->src1.temp_id == t) {
                    ins->src1.temp_id = src;
                    changed = true;
                }
                if (ins->src2.kind == OPER_TEMP && ins->src2.temp_id == t) {
                    ins->src2.temp_id = src;
                    changed = true;
                }
            }

            /* Mark the MOV as dead */
            for (int i = 0; i < fn->instr_count; i++) {
                IRInstr *ins = &fn->instrs[i];
                if (ins->op == IR_MOV && ins->dest.kind == OPER_TEMP &&
                    ins->dest.temp_id == t) {
                    ins->op = IR_NOP;
                    break;
                }
            }

            /* Must re-scan: replacements above may have changed MOV
               sources for later temps, making mov_src[] stale. */
            if (changed) break;
        }

        /* Loop-carried coalescing: for MOV tDst=tSrc where tDst has
         * 2 defs (e.g. pre-loop init + this MOV) and tSrc has 1 def,
         * rename tSrc → tDst and delete the MOV.  This is safe when
         * tDst is not used between tSrc's definition and this MOV, so
         * its old value has already been consumed. */
        if (!changed) {
            for (int t = 0; t < tc; t++) {
                if (def_count[t] != 2 || mov_src[t] < 0) continue;
                int src = mov_src[t];
                if (def_count[src] != 1) continue;

                /* find src's definition and the MOV position */
                int src_def_pos = -1, mov_pos = -1;
                for (int i = 0; i < fn->instr_count; i++) {
                    IRInstr *ins = &fn->instrs[i];
                    if (ins->dest.kind == OPER_TEMP && ins->dest.temp_id == src
                        && ins->op != IR_NOP)
                        src_def_pos = i;
                    if (ins->op == IR_MOV && ins->dest.kind == OPER_TEMP &&
                        ins->dest.temp_id == t && ins->src1.kind == OPER_TEMP &&
                        ins->src1.temp_id == src)
                        mov_pos = i;
                }
                if (src_def_pos < 0 || mov_pos < 0 || src_def_pos >= mov_pos)
                    continue;

                /* Check: tDst is not used between src def and the MOV */
                bool safe = true;
                for (int i = src_def_pos + 1; i < mov_pos; i++) {
                    IRInstr *ins = &fn->instrs[i];
                    if ((ins->src1.kind == OPER_TEMP && ins->src1.temp_id == t) ||
                        (ins->src2.kind == OPER_TEMP && ins->src2.temp_id == t)) {
                        safe = false;
                        break;
                    }
                }
                if (!safe) continue;

                /* Rename src → t (all occurrences) */
                for (int i = 0; i < fn->instr_count; i++) {
                    IRInstr *ins = &fn->instrs[i];
                    if (ins->dest.kind == OPER_TEMP && ins->dest.temp_id == src)
                        ins->dest.temp_id = t;
                    if (ins->src1.kind == OPER_TEMP && ins->src1.temp_id == src)
                        ins->src1.temp_id = t;
                    if (ins->src2.kind == OPER_TEMP && ins->src2.temp_id == src)
                        ins->src2.temp_id = t;
                }
                /* MOV is now 'mov t, t' → NOP */
                fn->instrs[mov_pos].op = IR_NOP;
                changed = true;
                break;
            }
        }

        free(def_count);
        free(mov_src);
    }

    /* Compact out NOPs */
    int w = 0;
    for (int i = 0; i < fn->instr_count; i++) {
        if (fn->instrs[i].op != IR_NOP) {
            if (w != i) fn->instrs[w] = fn->instrs[i];
            w++;
        }
    }
    fn->instr_count = w;
}

void opt_copyprop(IRProgram *ir)
{
    for (int i = 0; i < ir->func_count; i++)
        copyprop_func(&ir->funcs[i]);
    if (ir->top_level.instr_count > 0)
        copyprop_func(&ir->top_level);
}

