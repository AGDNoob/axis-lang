/*
 * ssa_range.c – Which values can an SSA temp have?
 *
 * Looks at the instruction that sets the temp, and at the conditions that must
 * have been true to get to a block: after "while i < n", i is not the largest
 * number of its type, so i + 1 does not wrap around.
 */

#include "axis_ssa.h"

enum {
    MAX_STEPS = 200,        /* definitions looked at per question */
    MAX_CONDITIONS = 50     /* conditions looked at per temp */
};

/* ═════════════════════════════════════════════════════════════
 * Definitions
 * ═════════════════════════════════════════════════════════════ */

static void defs_reserve(SSADefs *d, int temps)
{
    if (temps <= d->temp_cap) return;
    int cap = AXIS_MAX(temps, d->temp_cap * 2);
    d->def = (IRInstr *)xrealloc(d->def, (size_t)cap * sizeof(IRInstr));
    d->phi = (const SSAPhi **)xrealloc(d->phi, (size_t)cap * sizeof(SSAPhi *));
    d->compared = (bool *)xrealloc(d->compared, (size_t)cap * sizeof(bool));
    for (int t = d->temp_cap; t < cap; t++) {
        d->def[t] = (IRInstr){ .op = IR_NOP };
        d->phi[t] = NULL;
        d->compared[t] = false;
    }
    d->temp_cap = cap;
}

static void note_comparison(SSADefs *d, const IRInstr *ins)
{
    if (!ir_is_cmp(ins->op)) return;
    if (ins->src1.kind == OPER_TEMP) d->compared[ins->src1.temp_id] = true;
    if (ins->src2.kind == OPER_TEMP) d->compared[ins->src2.temp_id] = true;
}

/* Does a conditional jump lead to block b, and nothing else? */
static bool has_condition(const SSADefs *d, int b)
{
    const SSABlock *blk = &d->sf->blocks[b];
    if (b == 0 || blk->pred_count != 1) return false;
    IROpcode op = d->branch[blk->preds[0]].op;
    return op == IR_JZ || op == IR_JNZ;
}

static int parent_condition(const SSADefs *d, int b)
{
    int above = d->sf->blocks[b].idom;
    return above > 0 ? d->condition[above] : 0;
}

/* The condition of block b can only be about temps that are set above it */
static bool can_mention(const SSADefs *d, int b, int def_block)
{
    return b > 0 && (def_block < 0 || !ssa_dominates(d->sf, b, def_block));
}

/* Conditions are few and blocks are many, so go from one to the next directly */
static void find_conditions(SSADefs *d)
{
    int blocks = d->sf->block_count;
    d->condition = (int *)xmalloc((size_t)(blocks + 1) * sizeof(int));
    for (int b = 0; b < blocks; b++) d->condition[b] = has_condition(d, b) ? b : b == 0 ? 0 : -1;
    for (int b = 0; b < blocks; b++) {
        int at = b;
        while (at > 0 && d->condition[at] < 0) at = d->sf->blocks[at].idom;
        int found = at > 0 ? d->condition[at] : 0;
        for (at = b; at > 0 && d->condition[at] < 0; at = d->sf->blocks[at].idom)
            d->condition[at] = found;
    }
}

void ssa_defs_init(SSADefs *d, const SSAFunc *sf)
{
    const IRFunc *fn = sf->ir_func;
    memset(d, 0, sizeof(*d));
    d->sf = sf;
    defs_reserve(d, sf->ssa_temp_count + 1);
    d->branch = (IRInstr *)xcalloc((size_t)sf->block_count + 1, sizeof(IRInstr));

    for (int b = 0; b < sf->block_count; b++) {
        const SSABlock *blk = &sf->blocks[b];
        for (int p = 0; p < blk->phi_count; p++)
            if (!blk->phis[p].eliminated && blk->phis[p].dest >= 0)
                d->phi[blk->phis[p].dest] = &blk->phis[p];
        for (int i = blk->instr_start; i < blk->instr_end; i++) {
            const IRInstr *ins = &fn->instrs[i];
            note_comparison(d, ins);
            if (ins->op != IR_NOP && ins->dest.kind == OPER_TEMP &&
                !ir_reads_dest(ins->op))
                d->def[ins->dest.temp_id] = *ins;
        }
        if (blk->instr_end > blk->instr_start)
            d->branch[b] = fn->instrs[blk->instr_end - 1];
    }

    /* A conditional move gives its temp a second value */
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op == IR_CMOV && fn->instrs[i].dest.kind == OPER_TEMP)
            d->def[fn->instrs[i].dest.temp_id].op = IR_NOP;
    find_conditions(d);
}

void ssa_defs_free(SSADefs *d)
{
    free(d->def);
    free(d->phi);
    free(d->compared);
    free(d->branch);
    free(d->condition);
}

void ssa_defs_set(SSADefs *d, int temp, const IRInstr *ins)
{
    defs_reserve(d, temp + 1);
    defs_reserve(d, AXIS_MAX(ins->src1.kind == OPER_TEMP ? ins->src1.temp_id : 0,
                             ins->src2.kind == OPER_TEMP ? ins->src2.temp_id : 0) + 1);
    d->def[temp] = *ins;
    note_comparison(d, ins);
}

/* ═════════════════════════════════════════════════════════════
 * Conditions
 * ═════════════════════════════════════════════════════════════ */

/* Which comparison decided that block b runs after block 'from' instead of
 * another one?  Returns false if there is none. */
static bool edge_condition(const SSADefs *d, int from, int b, IRInstr *cmp, bool *is_true)
{
    const SSABlock *pred = &d->sf->blocks[from];
    const IRInstr  *jump = &d->branch[from];
    if ((jump->op != IR_JZ && jump->op != IR_JNZ) || pred->succ_count != 2 ||
        pred->succs[0] == pred->succs[1] || jump->src1.kind != OPER_TEMP)
        return false;

    *is_true = (jump->op == IR_JNZ) == (pred->succs[0] == b);
    *cmp = d->def[jump->src1.temp_id];
    while (cmp->op == IR_LOG_NOT && cmp->src1.kind == OPER_TEMP) {
        *cmp = d->def[cmp->src1.temp_id];
        *is_true = !*is_true;
    }
    return ir_is_cmp(cmp->op);
}

/* The same for a block that can only be reached in one way */
static bool entry_condition(const SSADefs *d, int b, IRInstr *cmp, bool *is_true)
{
    const SSABlock *blk = &d->sf->blocks[b];
    return b != 0 && blk->pred_count == 1 && edge_condition(d, blk->preds[0], b, cmp, is_true);
}

/* ═════════════════════════════════════════════════════════════
 * Ranges
 * ═════════════════════════════════════════════════════════════ */

static SSARange full_range(bool wide)
{
    return wide ? (SSARange){ INT64_MIN, INT64_MAX }
                : (SSARange){ INT32_MIN, INT32_MAX };
}

/* What an operand of this size can hold, whether its type has a sign or not */
static SSARange size_range(int size)
{
    if (size == 1) return (SSARange){ INT8_MIN, UINT8_MAX };
    if (size == 2) return (SSARange){ INT16_MIN, UINT16_MAX };
    return full_range(size > 4);
}

static bool contains(SSARange outer, SSARange r)
{
    return r.lo >= outer.lo && r.hi <= outer.hi;
}

/* Ranges of results.  A result that may wrap around can be anything. */

static SSARange range_add(SSARange a, SSARange b, bool wide)
{
    SSARange r;
    if (__builtin_add_overflow(a.lo, b.lo, &r.lo) ||
        __builtin_add_overflow(a.hi, b.hi, &r.hi) || !contains(full_range(wide), r))
        return full_range(wide);
    return r;
}

static SSARange range_neg(SSARange a, bool wide)
{
    if (a.lo == full_range(wide).lo) return full_range(wide);
    return (SSARange){ -a.hi, -a.lo };
}

static SSARange range_mul(SSARange a, SSARange b, bool wide)
{
    int64_t x[2] = { a.lo, a.hi }, y[2] = { b.lo, b.hi };
    SSARange r = { INT64_MAX, INT64_MIN };
    for (int i = 0; i < 4; i++) {
        int64_t p;
        if (__builtin_mul_overflow(x[i & 1], y[i >> 1], &p))
            return full_range(wide);
        r.lo = AXIS_MIN(r.lo, p);
        r.hi = AXIS_MAX(r.hi, p);
    }
    return contains(full_range(wide), r) ? r : full_range(wide);
}

/* The result of unsigned x / d or x >> k, given as x / 2^k */
static SSARange range_unsigned_div(SSARange x, uint64_t d, bool wide)
{
    if (x.lo >= 0)
        return (SSARange){ (int64_t)((uint64_t)x.lo / d),
                           (int64_t)((uint64_t)x.hi / d) };
    if (d == 1) return full_range(wide);
    return (SSARange){ 0, (int64_t)((wide ? UINT64_MAX : UINT32_MAX) / d) };
}

static SSARange range_div(const IRInstr *ins, SSARange x, bool wide)
{
    if (ins->src2.kind != OPER_IMM || ins->src2.imm == 0) return full_range(wide);
    int64_t d = ins->src2.imm;
    if (ins->extra)
        return range_unsigned_div(x, (uint64_t)ir_extend(d, wide ? 8 : 4, true), wide);
    if (d == -1) return full_range(wide);
    return d > 0 ? (SSARange){ x.lo / d, x.hi / d } : (SSARange){ x.hi / d, x.lo / d };
}

/* The remainder is smaller than the divisor and has the sign of x */
static SSARange range_mod(const IRInstr *ins, SSARange x, bool wide)
{
    SSARange full = full_range(wide);
    int64_t limit = full.hi;
    if (ins->src2.kind == OPER_IMM && ins->src2.imm != 0) {
        int64_t d = ins->src2.imm;
        uint64_t size = ins->extra ? (uint64_t)ir_extend(d, wide ? 8 : 4, true)
                                   : d < 0 ? 0 - (uint64_t)d : (uint64_t)d;
        if (size - 1 <= (uint64_t)full.hi) limit = (int64_t)(size - 1);
        else if (ins->extra && x.lo < 0) return full;
    } else if (ins->extra && x.lo < 0) {
        return full;
    }
    if (ins->extra || x.lo >= 0)
        return (SSARange){ 0, x.lo >= 0 ? AXIS_MIN(limit, x.hi) : limit };
    return (SSARange){ AXIS_MAX(-limit, x.lo), AXIS_MIN(limit, AXIS_MAX(x.hi, 0)) };
}

static SSARange range_shift(const IRInstr *ins, SSARange x, bool wide)
{
    if (ins->src2.kind != OPER_IMM) {
        /* Shifting right never makes a number larger */
        if (ins->op == IR_SHR && x.lo >= 0) return (SSARange){ 0, x.hi };
        return full_range(wide);
    }
    int k = (int)(ins->src2.imm & (wide ? 63 : 31));
    if (ins->op == IR_SHL) {
        if (k == (wide ? 63 : 31)) return full_range(wide);
        SSARange factor = { (int64_t)1 << k, (int64_t)1 << k };
        return range_mul(x, factor, wide);
    }
    if (ins->extra) return range_unsigned_div(x, (uint64_t)1 << k, wide);
    return (SSARange){ x.lo >> k, x.hi >> k };
}

/* All ones up to the highest bit of v */
static int64_t fill_bits(int64_t v)
{
    uint64_t u = (uint64_t)v;
    for (int s = 1; s < 64; s *= 2) u |= u >> s;
    return (int64_t)u;
}

static SSARange range_bits(IROpcode op, SSARange a, SSARange b, bool wide)
{
    if (op == IR_BIT_AND) {
        /* Not negative if one side is not, and not larger than that side */
        if (a.lo < 0 && b.lo < 0) return full_range(wide);
        int64_t hi = a.lo < 0 ? b.hi : b.lo < 0 ? a.hi : AXIS_MIN(a.hi, b.hi);
        return (SSARange){ 0, hi };
    }
    if (a.lo < 0 || b.lo < 0) return full_range(wide);
    return (SSARange){ 0, fill_bits(a.hi | b.hi) };
}

/* The low n bytes, extended */
static SSARange range_extend(SSARange x, int n, bool sign, bool wide)
{
    int64_t top = n >= 8 ? 0 : (int64_t)1 << (8 * n - 1);
    if (n >= 8 || (n >= 4 && !wide)) return x;
    SSARange r = sign ? (SSARange){ -top, top - 1 } : (SSARange){ 0, 2 * top - 1 };
    return contains(r, x) ? x : r;
}

static SSARange oper_range(SSADefs *d, const IROper *op, int block);
static void narrow(SSARange *r, int temp, bool wide, const IRInstr *cmp, bool is_true);

/* What the instruction that sets a temp can compute */
static SSARange def_range(SSADefs *d, const IRInstr *ins, bool wide, int block)
{
    if ((ins->dest.size > 4) != wide) return full_range(wide);
    switch (ins->op) {
    case IR_MOV: case IR_LOAD_IMM:
        if ((ins->src1.size > 4) != wide && ins->src1.kind != OPER_IMM)
            return full_range(wide);
        return oper_range(d, &ins->src1, block);

    case IR_CMP_EQ: case IR_CMP_NE: case IR_CMP_LT: case IR_CMP_LE:
    case IR_CMP_GT: case IR_CMP_GE: case IR_LOG_NOT: case IR_STR_EQ:
        return (SSARange){ 0, 1 };

    case IR_LOAD_VAR:
        return range_extend(full_range(wide), ins->src1.size, !ins->extra, wide);
    case IR_INDEX_LOAD: case IR_FIELD_LOAD:
        return range_extend(full_range(wide), ins->extra & 0xFF,
                            !(ins->extra & 0x100), wide);

    case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
    case IR_NEG: case IR_BIT_AND: case IR_BIT_OR: case IR_BIT_XOR:
    case IR_SHL: case IR_SHR:
        break;

    case IR_SEXT: case IR_ZEXT:
        return range_extend(oper_range(d, &ins->src1, block), ins->extra,
                            ins->op == IR_SEXT, wide);
    case IR_TRUNC: {
        SSARange x = oper_range(d, &ins->src1, block);
        return contains(full_range(false), x) ? x : full_range(false);
    }
    default:
        return full_range(wide);
    }

    SSARange a = oper_range(d, &ins->src1, block);
    if (ins->op == IR_NEG) return range_neg(a, wide);
    if (ins->op == IR_DIV) return range_div(ins, a, wide);
    if (ins->op == IR_MOD) return range_mod(ins, a, wide);
    if (ins->op == IR_SHL || ins->op == IR_SHR) return range_shift(ins, a, wide);

    SSARange b = oper_range(d, &ins->src2, block);
    switch (ins->op) {
    case IR_ADD: return range_add(a, b, wide);
    case IR_SUB: return b.lo == full_range(wide).lo
                        ? full_range(wide) : range_add(a, range_neg(b, wide), wide);
    case IR_MUL: return range_mul(a, b, wide);
    default:     return range_bits(ins->op, a, b, wide);
    }
}

/* What the paths into a block can bring, if the temp of the phi itself was
 * always from 0 to 'most' before */
static SSARange join_args(SSADefs *d, int temp, int64_t most, bool wide)
{
    SSARange full = full_range(wide), r = { full.hi, full.lo };
    const SSAPhi *phi = d->phi[temp];
    d->assumed[d->assumed_count] = temp;
    d->most[d->assumed_count++]  = most;
    for (int a = 0; a < phi->arg_count; a++) {
        if (phi->args[a] < 0) continue;     /* never comes this way */
        IROper arg = { .kind = OPER_TEMP, .size = wide ? 8 : 4,
                       .temp_id = phi->args[a] };
        SSARange x = oper_range(d, &arg, phi->arg_blocks[a]);
        IRInstr  cmp;
        bool     is_true;
        if (edge_condition(d, phi->arg_blocks[a], d->sf->def_block[temp], &cmp, &is_true))
            narrow(&x, phi->args[a], wide, &cmp, is_true);
        r.lo = AXIS_MIN(r.lo, x.lo);
        r.hi = AXIS_MAX(r.hi, x.hi);
    }
    d->assumed_count--;
    return r;
}

/* Counters of loops depend on themselves.  For them, assume that they never were
 * negative or above a limit before: if they do not get there then, they never
 * do.  The limit is what the condition of the loop allows. */
static SSARange phi_range(SSADefs *d, int temp, bool wide)
{
    SSARange full = full_range(wide);
    for (int i = 0; i < d->assumed_count; i++)
        if (d->assumed[i] == temp) return (SSARange){ 0, d->most[i] };
    if (d->assumed_count == (int)AXIS_ARRAY_LEN(d->assumed) ||
        d->sf->def_block[temp] == 0)
        return full;

    SSARange r = join_args(d, temp, full.hi, wide);
    if (r.lo < 0 && r.hi >= 0 && r.hi < full.hi) {
        int64_t most = r.hi;
        r = join_args(d, temp, most, wide);
        if (r.hi > most) return full;
    }
    return r.lo >= 0 && r.lo <= r.hi ? r : full;
}

/* Use that "temp cmp other" is true */
static void apply_condition(SSARange *r, IROpcode cmp, bool is_unsigned, SSARange o)
{
    SSARange n = *r;
    if (is_unsigned && cmp != IR_CMP_EQ && cmp != IR_CMP_NE) {
        /* Below a number without the top bit means not negative */
        if (o.lo < 0) return;
        if (cmp == IR_CMP_LT || cmp == IR_CMP_LE) n.lo = AXIS_MAX(n.lo, 0);
        else if (n.lo < 0) return;
    }
    switch (cmp) {
    case IR_CMP_EQ: n.lo = AXIS_MAX(n.lo, o.lo); n.hi = AXIS_MIN(n.hi, o.hi); break;
    case IR_CMP_NE:
        if (o.lo == o.hi && n.lo == o.lo && n.lo < n.hi) n.lo++;
        if (o.lo == o.hi && n.hi == o.hi && n.lo < n.hi) n.hi--;
        break;
    case IR_CMP_LT: if (o.hi > INT64_MIN) n.hi = AXIS_MIN(n.hi, o.hi - 1); break;
    case IR_CMP_LE: n.hi = AXIS_MIN(n.hi, o.hi); break;
    case IR_CMP_GT: if (o.lo < INT64_MAX) n.lo = AXIS_MAX(n.lo, o.lo + 1); break;
    default:        n.lo = AXIS_MAX(n.lo, o.lo); break;
    }
    if (n.lo <= n.hi) *r = n;       /* else this block never runs */
}

static bool is_temp(const IROper *op, int temp)
{
    return op->kind == OPER_TEMP && op->temp_id == temp;
}

/* Narrow r, the range of temp, down with a condition */
static void narrow(SSARange *r, int temp, bool wide, const IRInstr *cmp, bool is_true)
{
    if ((cmp->src1.size > 4) != wide) return;
    IROper    x = cmp->src1, y = cmp->src2;
    IROpcode op = is_true ? cmp->op : ir_cmp_opposite(cmp->op);
    if (is_temp(&y, temp)) {
        IROper t = x; x = y; y = t;
        op = ir_cmp_mirrored(op);
    }
    if (!is_temp(&x, temp) || is_temp(&y, temp)) return;
    SSARange other = y.kind == OPER_IMM ? (SSARange){ y.imm, y.imm } : full_range(wide);
    apply_condition(r, op, cmp->extra != 0, other);
}

/* Narrow r down with the conditions that lead to block */
static void apply_conditions(SSADefs *d, SSARange *r, int temp, bool wide, int block)
{
    if (temp >= d->temp_cap || !d->compared[temp]) return;
    int def_block = d->sf->def_block[temp];
    for (int b = d->condition[block], n = 0;
         n < MAX_CONDITIONS && can_mention(d, b, def_block);
         b = parent_condition(d, b), n++) {
        IRInstr cmp;
        bool is_true;
        if (entry_condition(d, b, &cmp, &is_true)) narrow(r, temp, wide, &cmp, is_true);
    }
}

static SSARange oper_range(SSADefs *d, const IROper *op, int block)
{
    if (op->kind == OPER_IMM) return (SSARange){ op->imm, op->imm };
    bool     wide = op->size > 4;
    SSARange r = size_range(op->size);
    if (op->kind != OPER_TEMP || d->steps++ > MAX_STEPS) return r;

    int t = op->temp_id;
    SSARange x = t >= d->temp_cap ? r
               : d->phi[t]        ? phi_range(d, t, wide)
               :                    def_range(d, &d->def[t], wide, block);
    r.lo = AXIS_MAX(r.lo, x.lo);
    r.hi = AXIS_MIN(r.hi, x.hi);
    apply_conditions(d, &r, t, wide, block);
    return r;
}

SSARange ssa_range(SSADefs *d, const IROper *op, int block)
{
    d->steps = d->assumed_count = 0;
    return oper_range(d, op, block);
}

/* ═════════════════════════════════════════════════════════════
 * Multiples
 * ═════════════════════════════════════════════════════════════ */

/* |c|, or c itself for unsigned types */
static uint64_t magnitude(int64_t c, int size, bool is_unsigned)
{
    if (is_unsigned) return (uint64_t)ir_extend(c, AXIS_MAX(size, 4), true);
    return c < 0 ? 0 - (uint64_t)c : (uint64_t)c;
}

/* Is "v == 0" the same as "x is a multiple of c"? */
static bool tests_multiple(const SSADefs *d, const IROper *v, const IROper *x,
                           uint64_t c, bool is_unsigned)
{
    if (v->kind != OPER_TEMP) return false;
    const IRInstr *ins = &d->def[v->temp_id];
    if (ins->src2.kind != OPER_IMM || !is_temp(&ins->src1, x->temp_id) ||
        (ins->dest.size > 4) != (x->size > 4))
        return false;
    if (ins->op == IR_BIT_AND)          /* the low bits are 0 */
        return (c & (c - 1)) == 0 && ((uint64_t)ins->src2.imm & (c - 1)) == c - 1;
    return ins->op == IR_MOD && ins->src2.imm != 0 &&
           (ins->extra != 0) == is_unsigned &&
           magnitude(ins->src2.imm, x->size, is_unsigned) % c == 0;
}

bool ssa_is_multiple(SSADefs *d, const IROper *op, int64_t c, bool is_unsigned,
                     int block)
{
    uint64_t m = magnitude(c, op->size, is_unsigned);
    if (op->kind != OPER_TEMP || op->temp_id >= d->temp_cap || m == 0) return false;

    /* x << k and x * (n << k) end with k zeros, x & mask with those of mask */
    const IRInstr *ins = &d->def[op->temp_id];
    if ((m & (m - 1)) == 0 && ins->src2.kind == OPER_IMM &&
        (ins->dest.size > 4) == (op->size > 4)) {
        uint64_t v = (uint64_t)ins->src2.imm;
        if (ins->op == IR_SHL) v = (uint64_t)1 << (v & (op->size > 4 ? 63 : 31));
        if ((ins->op == IR_SHL || ins->op == IR_MUL || ins->op == IR_BIT_AND) &&
            (v & (m - 1)) == 0)
            return true;
    }

    int def_block = d->sf->def_block[op->temp_id];
    for (int b = d->condition[block], n = 0;
         n < MAX_CONDITIONS && can_mention(d, b, def_block);
         b = parent_condition(d, b), n++) {
        IRInstr cmp;
        bool is_true;
        if (entry_condition(d, b, &cmp, &is_true) &&
            (is_true ? cmp.op : ir_cmp_opposite(cmp.op)) == IR_CMP_EQ &&
            cmp.src2.kind == OPER_IMM && cmp.src2.imm == 0 &&
            tests_multiple(d, &cmp.src1, op, m, is_unsigned))
            return true;
    }
    return false;
}
