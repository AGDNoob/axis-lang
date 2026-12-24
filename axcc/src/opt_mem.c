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
 * Variables to Temps
 *
 * Turns LOAD_VAR and STORE_VAR of a slot into copies from and to a temp, so
 * that the variable can live in a register, above all in loops.  A slot
 * qualifies if
 *   - no array, field or address of a variable starts at or below it
 *   - every access has the same offset, size and signedness
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    int  offset, size;
    int  is_unsigned;           /* -1: not loaded so far */
    int  temp_id;
    bool ok;
} VarSlot;

/* The slot operand of a LOAD_VAR or STORE_VAR, or NULL */
static const IROper *var_access(const IRInstr *ins)
{
    if (ins->op == IR_LOAD_VAR && ins->src1.kind == OPER_STACK) return &ins->src1;
    if (ins->op == IR_STORE_VAR && ins->dest.kind == OPER_STACK) return &ins->dest;
    return NULL;
}

/* Fill in slots and slot_at (the slot that owns the byte at -1 - index) */
static int find_var_slots(const IRFunc *fn, VarSlot *slots, int *slot_at)
{
    int limit = 0, count = 0;   /* limit: may be reached through an address */
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        const IROper *ops[] = { &ins->dest, &ins->src1, &ins->src2 };
        for (int k = 0; k < 3; k++)
            if (ops[k]->kind == OPER_STACK && ops[k] != var_access(ins))
                limit = AXIS_MIN(limit, ops[k]->stack_off);
    }

    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        const IROper *var = var_access(ins);
        if (!var) continue;

        int first = -(var->stack_off + var->size);  /* index of the top byte */
        if (slot_at[first] < 0) {
            slot_at[first] = count;
            slots[count++] = (VarSlot){ var->stack_off, var->size, -1, -1,
                                        var->stack_off + var->size <= limit };
        }
        VarSlot *slot = &slots[slot_at[first]];
        for (int b = first; b < first + var->size; b++) {
            if (slot_at[b] < 0) slot_at[b] = slot_at[first];
            if (slot_at[b] != slot_at[first])
                slot->ok = slots[slot_at[b]].ok = false;
        }
        if (slot->offset != var->stack_off || slot->size != var->size)
            slot->ok = false;

        if (ins->op == IR_LOAD_VAR) {
            int is_unsigned = ins->extra != 0;
            if (slot->is_unsigned < 0) slot->is_unsigned = is_unsigned;
            if (slot->is_unsigned != is_unsigned || ins->dest.size != var->size)
                slot->ok = false;
        } else if (ins->src1.kind != OPER_IMM &&
                   (ins->src1.kind != OPER_TEMP || ins->src1.size < var->size)) {
            slot->ok = false;
        }
    }
    return count;
}

void opt_vars_to_temps(IRFunc *fn)
{
    int n = fn->instr_count;
    if (n <= 0 || fn->stack_size <= 0) return;

    VarSlot *slots = (VarSlot *)xmalloc((size_t)n * sizeof(VarSlot));
    int *slot_at = (int *)xmalloc((size_t)fn->stack_size * sizeof(int));
    for (int i = 0; i < fn->stack_size; i++) slot_at[i] = -1;
    int count = find_var_slots(fn, slots, slot_at);

    IRInstr *out = (IRInstr *)xmalloc((size_t)(n + count) * sizeof(IRInstr));
    int w = 0;

    /* The slot of a parameter has its value from the start.  For all other
     * variables this load is never used and removed later on. */
    for (int s = 0; s < count; s++) {
        VarSlot *v = &slots[s];
        if (!v->ok) continue;
        v->temp_id = fn->temp_count++;
        out[w++] = (IRInstr){ .op = IR_LOAD_VAR,
            .dest = { .kind = OPER_TEMP, .size = v->size, .temp_id = v->temp_id },
            .src1 = { .kind = OPER_STACK, .size = v->size, .stack_off = v->offset },
            .extra = v->is_unsigned > 0 };
    }

    for (int i = 0; i < n; i++) {
        IRInstr ins = fn->instrs[i];
        const IROper *var = var_access(&ins);
        const VarSlot *v = var ? &slots[slot_at[-(var->stack_off + var->size)]] : NULL;
        if (v && v->ok) {
            IROper temp = { .kind = OPER_TEMP, .size = v->size, .temp_id = v->temp_id };
            bool is_unsigned = v->is_unsigned > 0;
            if (ins.op == IR_LOAD_VAR) {
                ins.op = IR_MOV;
                ins.src1 = temp;
                ins.extra = 0;
            } else {
                ins.dest = temp;
                ins.extra = 0;
                if (ins.src1.kind == OPER_IMM) {
                    ins.op = IR_LOAD_IMM;
                    ins.src1.imm = ir_canon(ins.src1.imm, v->size, is_unsigned);
                } else if (ins.src1.size == v->size) {
                    ins.op = IR_MOV;
                } else if (v->size == 4) {
                    ins.op = IR_TRUNC;
                } else {
                    ins.op = is_unsigned ? IR_ZEXT : IR_SEXT;
                    ins.extra = v->size;
                }
            }
        }
        out[w++] = ins;
    }

    fn->instrs = out;
    fn->instr_count = fn->instr_cap = w;
    free(slots);
    free(slot_at);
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
 *     never written keep their temp, if it was loaded in the first basic
 *     block and is not changed later.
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
    bool in_entry = true;           /* before the first label or jump? */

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

        if (ins->op == IR_JZ || ins->op == IR_JNZ || ins->op == IR_JMP)
            in_entry = false;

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
 * If a temp is only ever set by one MOV from another temp that is also set
 * once, use the source in its place and drop the MOV.
 * ═════════════════════════════════════════════════════════════ */

static bool replace_copy(IROper *op, const int *root)
{
    if (op->kind != OPER_TEMP || root[op->temp_id] == op->temp_id) return false;
    op->temp_id = root[op->temp_id];
    return true;
}

static bool replace_copies(IRFunc *fn)
{
    int  tc   = fn->temp_count;
    int *defs = opt_count_defs(fn);
    int *root = (int *)xmalloc((size_t)tc * sizeof(int));

    for (int t = 0; t < tc; t++) root[t] = t;
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_MOV && ins->dest.kind == OPER_TEMP &&
            ins->src1.kind == OPER_TEMP && defs[ins->dest.temp_id] == 1 &&
            defs[ins->src1.temp_id] == 1)
            root[ins->dest.temp_id] = ins->src1.temp_id;
    }
    /* Follow chains of copies */
    for (int t = 0; t < tc; t++)
        for (int hops = 0; root[t] != root[root[t]] && hops < tc; hops++)
            root[t] = root[root[t]];

    bool changed = false;
    for (int i = 0; i < fn->instr_count; i++) {
        IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_NOP) continue;
        if (ins->op == IR_MOV && ins->dest.kind == OPER_TEMP &&
            root[ins->dest.temp_id] != ins->dest.temp_id) {
            ins->op = IR_NOP;
            changed = true;
            continue;
        }
        changed |= replace_copy(&ins->src1, root);
        changed |= replace_copy(&ins->src2, root);
        if (ir_reads_dest(ins->op)) changed |= replace_copy(&ins->dest, root);
    }

    free(defs);
    free(root);
    return changed;
}

/* t2 = ...; t1 = t2  becomes  t1 = ...  if t2 is used for nothing else and
 * both are in one basic block with no use of t1 in between.  This is what
 * the counter of a loop looks like after SSA. */
static void merge_copy(IRFunc *fn, int mov, int *defs, int *uses)
{
    int dest = fn->instrs[mov].dest.temp_id, src = fn->instrs[mov].src1.temp_id;
    if (dest == src || defs[src] != 1) return;

    int seen = 1;       /* uses of src found so far; the MOV is one */
    for (int i = mov - 1; i >= 0; i--) {
        IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_NOP) continue;
        if (ir_defines(ins, src)) {
            if (seen != uses[src] || ins->op == IR_CMOV) return;
            for (int k = i + 1; k < mov; k++) {
                IRInstr *user = &fn->instrs[k];
                if (user->src1.kind == OPER_TEMP && user->src1.temp_id == src)
                    user->src1.temp_id = dest;
                if (user->src2.kind == OPER_TEMP && user->src2.temp_id == src)
                    user->src2.temp_id = dest;
                if (user->dest.kind == OPER_TEMP && user->dest.temp_id == src)
                    user->dest.temp_id = dest;
            }
            ins->dest.temp_id = dest;
            fn->instrs[mov].op = IR_NOP;
            uses[dest] += uses[src] - 1;
            uses[src] = defs[src] = 0;
            return;
        }
        if (ins->op == IR_LABEL || ins->op == IR_JMP || ins->op == IR_JZ ||
            ins->op == IR_JNZ || ins->op == IR_RET || ins->op == IR_RET_VOID)
            return;
        if (ir_uses(ins, dest) || ir_defines(ins, dest)) return;
        if (ins->src1.kind == OPER_TEMP && ins->src1.temp_id == src) seen++;
        if (ins->src2.kind == OPER_TEMP && ins->src2.temp_id == src) seen++;
        if (ins->dest.kind == OPER_TEMP && ins->dest.temp_id == src) seen++;
    }
}

static void copyprop_func(IRFunc *fn)
{
    if (fn->temp_count <= 0 || fn->instr_count == 0) return;

    replace_copies(fn);

    int *defs = opt_count_defs(fn), *uses = opt_count_uses(fn);
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_MOV && ins->dest.kind == OPER_TEMP &&
            ins->src1.kind == OPER_TEMP)
            merge_copy(fn, i, defs, uses);
    }
    free(defs);
    free(uses);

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

