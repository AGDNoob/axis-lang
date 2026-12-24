/*
 * ssa_arith.c – Simpler and cheaper arithmetic, in SSA form.
 *
 * ssa_arith goes over all instructions once.  Each one is first simplified as
 * far as possible with the help of the instructions that set its operands.
 * Divisions and remainders by constants that are left then become
 * multiplications, shifts and additions.  Their parts are ordinary
 * instructions: value numbering shares them between x / 10 and x % 10.
 *
 * Why the formulas for constants are correct: see find_magic, test_multiple and
 * test_low_bits.
 */

#include "axis_ssa.h"

__extension__ typedef unsigned __int128 UInt128;

typedef struct {
    SSAFunc *sf;
    SSADefs  defs;          /* holds the instructions as they were simplified,
                             * divisions are still divisions there */
    int     *uses;          /* temp → how often it is read by instructions that
                             * are finished, or not looked at so far */
    int      uses_cap;
    IRInstr *out;           /* the new instructions */
    int      count, cap;
    int      block;         /* where the instructions go */
    SrcLoc   loc;
} Arith;

static void simplify(Arith *a, IRInstr *ins);
static bool lower(Arith *a, const IRInstr *ins);

/* ═════════════════════════════════════════════════════════════
 * Instructions
 * ═════════════════════════════════════════════════════════════ */

static bool is_wide(const IROper *op) { return op->size > 4; }

static bool is_imm(const IROper *op) { return op->kind == OPER_IMM; }

static bool same_temp(const IROper *a, const IROper *b)
{
    return a->kind == OPER_TEMP && b->kind == OPER_TEMP && a->temp_id == b->temp_id;
}

/* Results of up to 4 bytes are calculated in 32 bits */
static int width(bool wide) { return wide ? 64 : 32; }

static IROper imm(int64_t v, bool wide)
{
    return (IROper){ .kind = OPER_IMM, .size = wide ? 8 : 4,
                     .imm = ir_canon(v, wide ? 8 : 4, false) };
}

static void count_use(Arith *a, const IROper *op, int n)
{
    if (op->kind == OPER_TEMP) a->uses[op->temp_id] += n;
}

static void count_uses(Arith *a, const IRInstr *ins, int n)
{
    count_use(a, &ins->src1, n);
    count_use(a, &ins->src2, n);
    if (ir_reads_dest(ins->op)) count_use(a, &ins->dest, n);
}

static void append(Arith *a, const IRInstr *ins)
{
    if (a->count >= a->cap) {
        a->cap = AXIS_MAX(64, a->cap * 2);
        a->out = (IRInstr *)xrealloc(a->out, (size_t)a->cap * sizeof(IRInstr));
    }
    a->out[a->count++] = *ins;
    count_uses(a, ins, 1);
}

/* Room for as many temps as the function has now */
static void grow_temps(Arith *a, int old_count)
{
    SSAFunc *sf = a->sf;
    int count = sf->ssa_temp_count;
    if (count <= a->uses_cap) return;

    int cap = AXIS_MAX(count, a->uses_cap * 2) + 16;
    int *def_block = (int *)arena_alloc(sf->arena, (size_t)cap * sizeof(int));
    memcpy(def_block, sf->def_block, (size_t)old_count * sizeof(int));
    sf->def_block = def_block;
    a->uses = (int *)xrealloc(a->uses, (size_t)cap * sizeof(int));
    for (int t = old_count; t < cap; t++) {
        def_block[t] = -1;
        a->uses[t] = 0;
    }
    a->uses_cap = cap;
}

static IROper new_temp(Arith *a, int size)
{
    int t = a->sf->ssa_temp_count++;
    grow_temps(a, t);
    a->sf->def_block[t] = a->block;
    return (IROper){ .kind = OPER_TEMP, .size = size, .temp_id = t };
}

/* Replace the instruction by dest = op.  A truth value can come from a wide
 * operand that is only 0 or 1. */
static void make_copy(IRInstr *ins, IROper op)
{
    ins->op    = op.kind == OPER_IMM               ? IR_LOAD_IMM
               : is_wide(&op) > is_wide(&ins->dest) ? IR_TRUNC : IR_MOV;
    ins->src1  = op;
    ins->src2  = (IROper){ 0 };
    ins->extra = 0;
}

static bool copy_of(IRInstr *ins, IROper op)
{
    make_copy(ins, op);
    return true;
}

static bool constant(IRInstr *ins, int64_t v)
{
    return copy_of(ins, imm(v, is_wide(&ins->dest)));
}

/* Replace the instruction by dest = x op y */
static bool become(IRInstr *ins, IROpcode op, IROper x, IROper y, int extra)
{
    ins->op    = op;
    ins->src1  = x;
    ins->src2  = y;
    ins->extra = extra;
    return true;
}

/* Finish an instruction */
static void place(Arith *a, const IRInstr *ins)
{
    if (ins->dest.kind == OPER_TEMP && !ir_reads_dest(ins->op))
        ssa_defs_set(&a->defs, ins->dest.temp_id, ins);
    if (!lower(a, ins)) append(a, ins);
}

/* Calculate x op y before the current instruction */
static IROper emit(Arith *a, IROpcode op, int size, IROper x, IROper y, int extra)
{
    IRInstr ins = { .op = op, .src1 = x, .src2 = y, .extra = extra, .loc = a->loc,
                    .dest = { .kind = OPER_TEMP, .size = size, .temp_id = -1 } };
    simplify(a, &ins);
    if (ins.op == IR_LOAD_IMM || ins.op == IR_MOV) return ins.src1;
    ins.dest = new_temp(a, size);
    place(a, &ins);
    return ins.dest;
}

/* The same for the common case that y is a constant */
static IROper emit_imm(Arith *a, IROpcode op, IROper x, int64_t c, int extra)
{
    bool wide = is_wide(&x);
    return emit(a, op, wide ? 8 : 4, x, imm(c, wide), extra);
}

static IROper emit_convert(Arith *a, IROpcode op, int size, IROper x, int from)
{
    return emit(a, op, size, x, (IROper){ 0 }, from);
}

/* ═════════════════════════════════════════════════════════════
 * Patterns
 * ═════════════════════════════════════════════════════════════ */

/* The instruction that sets the operand, if both have the same width.
 * IR_NOP if it is not known. */
static IRInstr def_of(const Arith *a, const IROper *op)
{
    if (op->kind == OPER_TEMP && op->temp_id >= 0 && op->temp_id < a->defs.temp_cap) {
        const IRInstr *def = &a->defs.def[op->temp_id];
        if (is_wide(&def->dest) == is_wide(op)) return *def;
    }
    return (IRInstr){ .op = IR_NOP };
}

/* Does nothing else read the operand?  Then the instruction that sets it goes
 * away if this one does not need it any more. */
static bool only_use(const Arith *a, const IROper *op)
{
    return op->kind == OPER_TEMP && a->uses[op->temp_id] == 0;
}

/* Is the operand set by "x op constant"? */
static bool set_by(const Arith *a, const IROper *op, IROpcode opcode, IRInstr *def)
{
    *def = def_of(a, op);
    return def->op == opcode && is_imm(&def->src2);
}

static int64_t fold(IROpcode op, int64_t x, int64_t y, bool wide)
{
    int64_t r = 0;
    ir_fold_binary(op, x, y, wide ? 8 : 4, false, &r);
    return r;
}

/* The value of a constant divisor, without its sign */
static uint64_t divisor(const IRInstr *ins)
{
    int64_t c = ins->src2.imm;
    if (ins->extra) return (uint64_t)ir_extend(c, AXIS_MAX(ins->dest.size, 4), true);
    return c < 0 ? 0 - (uint64_t)c : (uint64_t)c;
}

static bool is_power_of_2(uint64_t v) { return v != 0 && (v & (v - 1)) == 0; }

/* The number of zero bits at the end of v, which is not 0 */
static int low_zeros(uint64_t v)
{
    int n = 0;
    while (!(v & 1)) { v >>= 1; n++; }
    return n;
}

static int64_t smallest(bool wide) { return wide ? INT64_MIN : INT32_MIN; }
static int64_t largest(bool wide)  { return wide ? INT64_MAX : INT32_MAX; }

static SSARange range_of(Arith *a, const IROper *op)
{
    return ssa_range(&a->defs, op, a->block);
}

/* The largest |x| */
static uint64_t largest_magnitude(SSARange r)
{
    uint64_t lo = r.lo < 0 ? 0 - (uint64_t)r.lo : 0;
    uint64_t hi = r.hi > 0 ? (uint64_t)r.hi : 0;
    return AXIS_MAX(lo, hi);
}

/* The largest value of x as an unsigned number */
static uint64_t largest_unsigned(SSARange r, bool wide)
{
    return r.lo >= 0 ? (uint64_t)r.hi : wide ? UINT64_MAX : UINT32_MAX;
}

/* The number that undoes a multiplication by an odd d: d * inverse(d) is 1 in
 * 64 bits, and in 32 bits as well.  Each step doubles the correct low bits,
 * d itself has 3 of them. */
static uint64_t inverse(uint64_t d)
{
    uint64_t v = d;
    for (int i = 0; i < 5; i++) v *= 2 - d * v;
    return v;
}

/* ═════════════════════════════════════════════════════════════
 * Simplification
 *
 * Every function looks at one kind of instruction, and returns true if it
 * changed it.
 * ═════════════════════════════════════════════════════════════ */

/* (v << k) + (v >> (bits - k)), the same with | or ^ */
static bool simplify_rotation(Arith *a, IRInstr *ins)
{
    bool    wide = is_wide(&ins->dest);
    IRInstr left = def_of(a, &ins->src1), right = def_of(a, &ins->src2);
    if (left.op == IR_SHR) { IRInstr t = left; left = right; right = t; }
    if (left.op != IR_SHL || right.op != IR_SHR || !right.extra ||
        !is_imm(&left.src2) || !is_imm(&right.src2) ||
        !same_temp(&left.src1, &right.src1) || is_wide(&left.dest) != wide ||
        is_wide(&right.dest) != wide || left.src2.imm <= 0 || right.src2.imm <= 0 ||
        left.src2.imm + right.src2.imm != width(wide))
        return false;
    return become(ins, IR_ROL, left.src1, left.src2, 0);
}

static bool simplify_add(Arith *a, IRInstr *ins)
{
    IROper *x = &ins->src1, *y = &ins->src2;
    bool wide = is_wide(&ins->dest);
    IRInstr dx, dy;

    if (is_imm(y)) {
        if (y->imm == 0) return copy_of(ins, *x);
        if (!only_use(a, x)) return false;
        if (set_by(a, x, IR_ADD, &dx))          /* (v + c) + d */
            return become(ins, IR_ADD, dx.src1,
                          imm(fold(IR_ADD, dx.src2.imm, y->imm, wide), wide), 0);
        dx = def_of(a, x);
        if (dx.op == IR_SUB && is_imm(&dx.src1))  /* (c - v) + d */
            return become(ins, IR_SUB,
                          imm(fold(IR_ADD, dx.src1.imm, y->imm, wide), wide),
                          dx.src2, 0);
        return false;
    }

    if (same_temp(x, y)) return become(ins, IR_SHL, *x, imm(1, wide), 0);
    if (simplify_rotation(a, ins)) return true;
    dx = def_of(a, x);
    dy = def_of(a, y);
    if (dy.op == IR_NEG) return become(ins, IR_SUB, *x, dy.src1, 0);
    if (dx.op == IR_NEG) return become(ins, IR_SUB, *y, dx.src1, 0);
    if (dx.op == IR_ADD && dy.op == IR_ADD && is_imm(&dx.src2) &&
        is_imm(&dy.src2) && only_use(a, x) && only_use(a, y)) {
        IROper sum = emit(a, IR_ADD, ins->dest.size, dx.src1, dy.src1, 0);
        return become(ins, IR_ADD, sum,
                      imm(fold(IR_ADD, dx.src2.imm, dy.src2.imm, wide), wide), 0);
    }
    return false;
}

static bool simplify_sub(Arith *a, IRInstr *ins)
{
    IROper *x = &ins->src1, *y = &ins->src2;
    bool wide = is_wide(&ins->dest);

    if (is_imm(y))
        return become(ins, IR_ADD, *x, imm(fold(IR_SUB, 0, y->imm, wide), wide), 0);
    if (same_temp(x, y)) return constant(ins, 0);

    IRInstr dy = def_of(a, y);
    if (dy.op == IR_NEG) return become(ins, IR_ADD, *x, dy.src1, 0);
    if (is_imm(x)) {
        if (x->imm == 0) return become(ins, IR_NEG, *y, (IROper){ 0 }, 0);
        if (!only_use(a, y)) return false;
        if (dy.op == IR_ADD && is_imm(&dy.src2))  /* c - (v + d) */
            return become(ins, IR_SUB,
                          imm(fold(IR_SUB, x->imm, dy.src2.imm, wide), wide),
                          dy.src1, 0);
        if (dy.op == IR_SUB && is_imm(&dy.src1))  /* c - (d - v) */
            return become(ins, IR_ADD, dy.src2,
                          imm(fold(IR_SUB, x->imm, dy.src1.imm, wide), wide), 0);
        return false;
    }

    if (dy.op == IR_BIT_AND && is_imm(&dy.src2) && same_temp(&dy.src1, x))
        return become(ins, IR_BIT_AND, *x, imm(~dy.src2.imm, wide), 0);
    if (dy.op == IR_MUL && is_imm(&dy.src2)) {
        /* v - v / c * c */
        IRInstr div;
        if (set_by(a, &dy.src1, IR_DIV, &div) && same_temp(&div.src1, x) &&
            div.src2.imm == dy.src2.imm && divisor(&div) > 1)
            return become(ins, IR_MOD, *x, div.src2, div.extra);
    }
    return false;
}

static bool simplify_mul(Arith *a, IRInstr *ins)
{
    IROper *x = &ins->src1;
    bool wide = is_wide(&ins->dest);
    if (!is_imm(&ins->src2)) return false;
    int64_t c = ins->src2.imm;

    if (c == 0)  return constant(ins, 0);
    if (c == 1)  return copy_of(ins, *x);
    if (c == -1) return become(ins, IR_NEG, *x, (IROper){ 0 }, 0);

    IRInstr dx = def_of(a, x);
    if (only_use(a, x)) {
        if (dx.op == IR_MUL && is_imm(&dx.src2))
            return become(ins, IR_MUL, dx.src1,
                          imm(fold(IR_MUL, dx.src2.imm, c, wide), wide), 0);
        if (dx.op == IR_SHL && is_imm(&dx.src2))
            return become(ins, IR_MUL, dx.src1,
                          imm(fold(IR_SHL, c, dx.src2.imm, wide), wide), 0);
        if (dx.op == IR_NEG)
            return become(ins, IR_MUL, dx.src1, imm(fold(IR_SUB, 0, c, wide), wide), 0);
    }
    /* lower() rounds v / c * c down without a multiplication */
    if (dx.op == IR_DIV && is_imm(&dx.src2) && dx.src2.imm == c) return false;

    uint64_t bits = wide ? (uint64_t)c : (uint32_t)c;
    if (is_power_of_2(bits))
        return become(ins, IR_SHL, *x, imm(low_zeros(bits), wide), 0);
    return false;
}

static bool simplify_shift(Arith *a, IRInstr *ins)
{
    IROper *x = &ins->src1;
    bool wide = is_wide(&ins->dest);
    if (!is_imm(&ins->src2)) return false;
    int bits = width(wide), k = (int)(ins->src2.imm & (bits - 1));
    if (k == 0) return copy_of(ins, *x);
    if (ins->src2.imm != k) {
        ins->src2 = imm(k, wide);
        return true;
    }

    IRInstr dx = def_of(a, x);
    bool by_const = is_imm(&dx.src2);
    int k1 = by_const ? (int)(dx.src2.imm & (bits - 1)) : 0;
    uint64_t ones = wide ? UINT64_MAX : UINT32_MAX;

    if (ins->op == IR_SHL) {
        if (!by_const) return false;
        if (dx.op == IR_SHR && k1 == k)         /* clears the low bits */
            return become(ins, IR_BIT_AND, dx.src1, imm((int64_t)(ones << k), wide), 0);
        if (dx.op == IR_DIV && !dx.extra && dx.src2.imm > 0 &&
            (uint64_t)dx.src2.imm == (uint64_t)1 << k)
            return become(ins, IR_MUL, *x, dx.src2, 0);
        if (!only_use(a, x)) return false;
        if (dx.op == IR_SHL)
            return k + k1 < bits ? become(ins, IR_SHL, dx.src1, imm(k + k1, wide), 0)
                                 : constant(ins, 0);
        if (dx.op == IR_MUL)
            return become(ins, IR_MUL, dx.src1,
                          imm(fold(IR_SHL, dx.src2.imm, k, wide), wide), 0);
        return false;
    }

    if (!ins->extra && range_of(a, x).lo >= 0) {
        ins->extra = 1;                         /* no sign to keep */
        return true;
    }
    if (dx.op == IR_SHR && by_const && (dx.extra != 0) == (ins->extra != 0) &&
        only_use(a, x)) {
        if (k + k1 >= bits && ins->extra) return constant(ins, 0);
        return become(ins, IR_SHR, dx.src1, imm(AXIS_MIN(k + k1, bits - 1), wide),
                      ins->extra);
    }
    if (ins->extra && k == bits - 1 && dx.op == IR_SHR && by_const && !dx.extra)
        return become(ins, IR_SHR, dx.src1, ins->src2, 1);  /* only the sign */
    return false;
}

static bool simplify_bits(Arith *a, IRInstr *ins)
{
    IROper *x = &ins->src1, *y = &ins->src2;
    bool wide = is_wide(&ins->dest);

    if (same_temp(x, y))
        return ins->op == IR_BIT_XOR ? constant(ins, 0) : copy_of(ins, *x);
    if (ins->op != IR_BIT_AND && simplify_rotation(a, ins)) return true;
    if (!is_imm(y)) return false;
    int64_t c = y->imm;

    if (c == 0)
        return ins->op == IR_BIT_AND ? constant(ins, 0) : copy_of(ins, *x);
    if (c == -1 && ins->op == IR_BIT_AND) return copy_of(ins, *x);
    if (c == -1 && ins->op == IR_BIT_OR)  return constant(ins, -1);

    IRInstr dx;
    if (only_use(a, x) && set_by(a, x, ins->op, &dx))
        return become(ins, ins->op, dx.src1,
                      imm(fold(ins->op, dx.src2.imm, c, wide), wide), 0);
    if (ins->op != IR_BIT_AND) return false;

    /* The mask keeps all bits that x can have */
    SSARange r = range_of(a, x);
    uint64_t used = (uint64_t)r.hi;
    for (int s = 1; s < 64; s *= 2) used |= used >> s;
    if (r.lo >= 0 && (used & ~(uint64_t)c) == 0) return copy_of(ins, *x);

    /* Only looks at bits that the conversion did not change */
    dx = def_of(a, x);
    if ((dx.op == IR_SEXT || dx.op == IR_ZEXT) && dx.extra < 8 && c > 0 &&
        ((uint64_t)c >> (8 * dx.extra)) == 0 && only_use(a, x) &&
        is_wide(&dx.src1) == wide) {
        *x = dx.src1;
        return true;
    }
    return false;
}

static bool simplify_neg(Arith *a, IRInstr *ins)
{
    IRInstr dx = def_of(a, &ins->src1);
    bool wide = is_wide(&ins->dest);
    if (dx.op == IR_NEG) return copy_of(ins, dx.src1);
    if (!only_use(a, &ins->src1)) return false;
    if (dx.op == IR_SUB) return become(ins, IR_SUB, dx.src2, dx.src1, 0);
    if (dx.op == IR_MUL && is_imm(&dx.src2))
        return become(ins, IR_MUL, dx.src1,
                      imm(fold(IR_SUB, 0, dx.src2.imm, wide), wide), 0);
    return false;
}

/* x / c where x is known to be a multiple of c: shift out the factor 2^k and
 * multiply by the inverse of the rest.  (n * c) * inverse(c) is n, also if the
 * sign bit is just another bit. */
static bool divide_exactly(Arith *a, IRInstr *ins)
{
    bool wide = is_wide(&ins->dest);
    int  k = low_zeros(divisor(ins));
    int64_t odd = ins->extra ? (int64_t)(divisor(ins) >> k) : ins->src2.imm >> k;
    if (odd == 1) return become(ins, IR_SHR, ins->src1, imm(k, wide), ins->extra);
    IROper x = emit_imm(a, IR_SHR, ins->src1, k, ins->extra);
    return become(ins, IR_MUL, x, imm((int64_t)inverse((uint64_t)odd), wide), 0);
}

/* (v / c1) / c2 is v / (c1 * c2), with any signs */
static bool join_divisions(Arith *a, IRInstr *ins)
{
    IRInstr dx;
    bool wide = is_wide(&ins->dest);
    if (!only_use(a, &ins->src1)) return false;
    if (ins->extra && set_by(a, &ins->src1, IR_SHR, &dx) && dx.extra)
        dx.src2.imm = (int64_t)((uint64_t)1 << (dx.src2.imm & (width(wide) - 1)));
    else if (!set_by(a, &ins->src1, IR_DIV, &dx) ||
             (dx.extra != 0) != (ins->extra != 0) || divisor(&dx) <= 1)
        return false;

    UInt128 both = (UInt128)divisor(&dx) * divisor(ins);
    uint64_t limit = ins->extra ? wide ? UINT64_MAX : UINT32_MAX
                                : (uint64_t)largest(wide) + 1;
    if (both > limit) return constant(ins, 0);
    bool negative = !ins->extra && (dx.src2.imm < 0) != (ins->src2.imm < 0);
    if (!ins->extra && both == limit && !negative) return false;    /* no such number */
    return become(ins, IR_DIV, dx.src1,
                  imm((int64_t)(negative ? 0 - (uint64_t)both : (uint64_t)both), wide),
                  ins->extra);
}

static bool simplify_div(Arith *a, IRInstr *ins)
{
    IROper *x = &ins->src1;
    bool wide = is_wide(&ins->dest);
    if (!is_imm(&ins->src2) || ins->src2.imm == 0 || x->kind != OPER_TEMP)
        return false;
    int64_t  c = ins->src2.imm;
    uint64_t d = divisor(ins);
    SSARange r = range_of(a, x);

    if (c == 1) return copy_of(ins, *x);
    if (d == 1)     /* by -1: the smallest number must still stop the program */
        return r.lo > smallest(wide) &&
               become(ins, IR_NEG, *x, (IROper){ 0 }, 0);
    if (!ins->extra && c > 0 && r.lo >= 0) {
        ins->extra = 1;
        return true;
    }
    if (d > (ins->extra ? largest_unsigned(r, wide) : largest_magnitude(r)))
        return constant(ins, 0);
    if (ins->extra && is_power_of_2(d))
        return become(ins, IR_SHR, *x, imm(low_zeros(d), wide), 1);
    if (join_divisions(a, ins)) return true;
    if (ssa_is_multiple(&a->defs, x, c, ins->extra != 0, a->block))
        return divide_exactly(a, ins);
    return false;
}

static bool simplify_mod(Arith *a, IRInstr *ins)
{
    IROper *x = &ins->src1;
    bool wide = is_wide(&ins->dest);
    if (!is_imm(&ins->src2) || ins->src2.imm == 0 || x->kind != OPER_TEMP)
        return false;
    int64_t  c = ins->src2.imm;
    uint64_t d = divisor(ins);
    SSARange r = range_of(a, x);

    if (d == 1)
        return (c == 1 || r.lo > smallest(wide)) && constant(ins, 0);
    if (!ins->extra && c < 0 && c != smallest(wide)) {
        ins->src2 = imm(-c, wide);              /* the sign of c is ignored */
        return true;
    }
    if (!ins->extra && c > 0 && r.lo >= 0) {
        ins->extra = 1;
        return true;
    }
    if (d > (ins->extra ? largest_unsigned(r, wide) : largest_magnitude(r)))
        return copy_of(ins, *x);
    if (ins->extra && is_power_of_2(d))
        return become(ins, IR_BIT_AND, *x, imm((int64_t)(d - 1), wide), 0);

    IRInstr dx;
    if (only_use(a, x) && set_by(a, x, IR_MOD, &dx) &&
        (dx.extra != 0) == (ins->extra != 0) && dx.src2.imm != 0 &&
        divisor(&dx) % d == 0) {
        *x = dx.src1;
        return true;
    }
    if (ssa_is_multiple(&a->defs, x, c, ins->extra != 0, a->block))
        return constant(ins, 0);
    return false;
}

/* The result of x cmp y if the ranges are enough to know it, else -1 */
static int known_result(IROpcode cmp, SSARange x, SSARange y, bool is_unsigned)
{
    switch (cmp) {
    case IR_CMP_EQ:
        if (x.lo > y.hi || x.hi < y.lo) return 0;
        return x.lo == x.hi && y.lo == y.hi && x.lo == y.lo ? 1 : -1;
    case IR_CMP_LT:
        if (is_unsigned && (x.lo < 0 || y.lo < 0)) return -1;
        return x.hi < y.lo ? 1 : x.lo >= y.hi ? 0 : -1;
    case IR_CMP_GT:
        return known_result(IR_CMP_LT, y, x, is_unsigned);
    default: {
        int r = known_result(ir_cmp_opposite(cmp), x, y, is_unsigned);
        return r < 0 ? r : !r;
    }
    }
}

/* v % 2^k == c.  The remainder has the sign of v, so for c != 0 compare the low
 * bits and the sign at the same time. */
static bool test_low_bits(Arith *a, IRInstr *ins, const IRInstr *mod)
{
    bool     wide = is_wide(&ins->src1);
    int64_t  c = ins->src2.imm;
    uint64_t low = divisor(mod) - 1, sign = 0;
    if (c != 0 && !mod->extra) sign = (uint64_t)smallest(wide);
    ins->src1 = emit_imm(a, IR_BIT_AND, mod->src1, (int64_t)(sign | low), 0);
    ins->src2 = imm((int64_t)((uint64_t)c & (sign | low)), wide);
    return true;
}

/* x == c and x != c */
static bool simplify_equal(Arith *a, IRInstr *ins, SSARange r)
{
    IROper  *x = &ins->src1;
    bool     wide = is_wide(x), eq = ins->op == IR_CMP_EQ;
    int64_t  c = ins->src2.imm;
    IRInstr  dx = def_of(a, x);

    /* A single bit is not 0, instead of equal to itself */
    if (dx.op == IR_BIT_AND && is_imm(&dx.src2) && c == dx.src2.imm &&
        is_power_of_2(wide ? (uint64_t)c : (uint32_t)c)) {
        ins->op = eq ? IR_CMP_NE : IR_CMP_EQ;
        ins->src2.imm = 0;
        return true;
    }
    /* Already a truth value.  Tests of a bit stay comparisons, the code
     * generator joins those with a jump. */
    if (r.lo == 0 && r.hi == 1 && dx.op != IR_BIT_AND) {
        if (eq == (c == 1)) return copy_of(ins, *x);
        return become(ins, IR_LOG_NOT, *x, (IROper){ 0 }, 0);
    }
    if (dx.op == IR_MOD && is_imm(&dx.src2) && is_power_of_2(divisor(&dx)) &&
        divisor(&dx) > 1 && (c == 0 || only_use(a, x)))
        return test_low_bits(a, ins, &dx);
    if (!only_use(a, x)) return false;

    if (dx.op == IR_ADD && is_imm(&dx.src2)) {
        ins->src2 = imm(fold(IR_SUB, c, dx.src2.imm, wide), wide);
        *x = dx.src1;
        return true;
    }
    if (dx.op == IR_SUB && is_imm(&dx.src1)) {
        ins->src2 = imm(fold(IR_SUB, dx.src1.imm, c, wide), wide);
        *x = dx.src2;
        return true;
    }
    if (dx.op == IR_NEG) {
        ins->src2 = imm(fold(IR_SUB, 0, c, wide), wide);
        *x = dx.src1;
        return true;
    }
    if (dx.op == IR_BIT_XOR && is_imm(&dx.src2)) {
        ins->src2 = imm(c ^ dx.src2.imm, wide);
        *x = dx.src1;
        return true;
    }
    if (c == 0 && (dx.op == IR_SUB || dx.op == IR_BIT_XOR))
        return become(ins, ins->op, dx.src1, dx.src2, 0);
    return false;
}

/* Compare the 4-byte numbers instead of their 8-byte extensions */
static bool compare_narrow(Arith *a, IRInstr *ins)
{
    IRInstr dx = def_of(a, &ins->src1), dy = def_of(a, &ins->src2);
    bool equality = ins->op == IR_CMP_EQ || ins->op == IR_CMP_NE;
    if ((dx.op != IR_SEXT && dx.op != IR_ZEXT) || !is_wide(&dx.dest) ||
        dx.extra != 4 || is_wide(&dx.src1))
        return false;
    /* The order of numbers without a sign is only kept as such */
    bool is_unsigned = dx.op == IR_ZEXT;
    if (!is_unsigned && ins->extra && !equality) return false;

    IROper y;
    if (is_imm(&ins->src2)) {
        int64_t c = ins->src2.imm;
        if (ir_extend(c, 4, is_unsigned) != c) return false;
        y = imm(c, false);
    } else {
        if (dy.op != dx.op || dy.extra != 4 || is_wide(&dy.src1)) return false;
        y = dy.src1;
    }
    return become(ins, ins->op, dx.src1, y, is_unsigned && !equality);
}

static bool simplify_cmp(Arith *a, IRInstr *ins)
{
    IROper *x = &ins->src1, *y = &ins->src2;
    if (is_imm(x)) {
        IROper t = *x; *x = *y; *y = t;
        ins->op = ir_cmp_mirrored(ins->op);
        return true;
    }
    if (same_temp(x, y))
        return constant(ins, ins->op == IR_CMP_EQ || ins->op == IR_CMP_LE ||
                             ins->op == IR_CMP_GE);

    SSARange rx = range_of(a, x), ry = range_of(a, y);
    int known = known_result(ins->op, rx, ry, ins->extra != 0);
    if (known >= 0) return constant(ins, known);
    if (compare_narrow(a, ins)) return true;
    if (!is_imm(y)) return false;
    if (ins->op == IR_CMP_EQ || ins->op == IR_CMP_NE)
        return simplify_equal(a, ins, rx);

    /* Without a sign, only 0 is below 1 */
    if (ins->extra || rx.lo >= 0) {
        bool below = ins->op == IR_CMP_LT || ins->op == IR_CMP_LE;
        bool strict = ins->op == IR_CMP_LT || ins->op == IR_CMP_GE;
        if (y->imm == (strict ? 1 : 0))
            return become(ins, below ? IR_CMP_EQ : IR_CMP_NE, *x,
                          imm(0, is_wide(x)), 0);
    }
    return false;
}

static bool simplify_not(Arith *a, IRInstr *ins)
{
    IRInstr dx = def_of(a, &ins->src1);
    SSARange r = range_of(a, &ins->src1);
    if (r.lo > 0 || r.hi < 0) return constant(ins, 0);
    if (ir_is_cmp(dx.op))
        return become(ins, ir_cmp_opposite(dx.op), dx.src1, dx.src2, dx.extra);
    if (dx.op == IR_LOG_NOT) {
        r = range_of(a, &dx.src1);
        if (r.lo >= 0 && r.hi <= 1) return copy_of(ins, dx.src1);
        return become(ins, IR_CMP_NE, dx.src1, imm(0, is_wide(&dx.src1)), 0);
    }
    return false;
}

/* IR_SEXT and IR_ZEXT */
static bool simplify_extend(Arith *a, IRInstr *ins)
{
    IROper *x = &ins->src1;
    bool wide = is_wide(&ins->dest), sign = ins->op == IR_SEXT;
    int  n = ins->extra;

    /* A number that fits does not change */
    if (is_wide(x) == wide) {
        int64_t top = n < 8 ? (int64_t)1 << (8 * n - 1) : 0;
        SSARange r = range_of(a, x);
        if (n >= (wide ? 8 : 4) || (sign ? r.lo >= -top && r.hi < top
                                         : r.lo >= 0 && r.hi < 2 * top))
            return copy_of(ins, *x);
    }

    IRInstr dx = def_of(a, x);
    if (dx.op == IR_TRUNC) {                    /* n is at most 4 */
        *x = dx.src1;
        return true;
    }
    if (dx.op == IR_BIT_AND && is_imm(&dx.src2) && n < 8) {
        uint64_t low = ((uint64_t)1 << (8 * n)) - 1;
        if (((uint64_t)dx.src2.imm & low) == low) {
            *x = dx.src1;
            return true;
        }
    }
    if (dx.op != IR_SEXT && dx.op != IR_ZEXT) return false;
    if (n <= dx.extra) {                        /* the low n bytes are the same */
        *x = dx.src1;
        return true;
    }
    /* The number was extended before, go all the way at once */
    if (dx.op == IR_ZEXT || sign)
        return become(ins, dx.op, dx.src1, (IROper){ 0 }, dx.extra);
    return false;
}

static bool simplify_trunc(Arith *a, IRInstr *ins)
{
    IRInstr dx = def_of(a, &ins->src1);
    if (dx.op != IR_SEXT && dx.op != IR_ZEXT) return false;
    if (dx.extra >= 4) return copy_of(ins, dx.src1);
    return become(ins, dx.op, dx.src1, (IROper){ 0 }, dx.extra);
}

/* Use what a copy was made of */
static void resolve(const Arith *a, IROper *op)
{
    while (op->kind == OPER_TEMP) {
        IRInstr def = def_of(a, op);
        if (def.op != IR_LOAD_IMM && def.op != IR_MOV) return;
        if (is_imm(&def.src1)) {
            op->kind = OPER_IMM;
            op->imm  = def.src1.imm;
        } else if (def.src1.kind == OPER_TEMP && is_wide(&def.src1) == is_wide(op)) {
            op->temp_id = def.src1.temp_id;
        } else {
            return;
        }
    }
}

static bool simplify_step(Arith *a, IRInstr *ins)
{
    resolve(a, &ins->src1);
    resolve(a, &ins->src2);

    int64_t r;
    if (ins->op != IR_LOAD_IMM && ins->op != IR_MOV && ins->dest.kind == OPER_TEMP &&
        is_imm(&ins->src1) && (is_imm(&ins->src2) || ins->src2.kind == OPER_NONE) &&
        !ir_reads_dest(ins->op) &&
        ir_fold_instr(ins, ins->src1.imm, ins->src2.imm, &r)) {
        make_copy(ins, (IROper){ .kind = OPER_IMM, .size = ins->dest.size, .imm = r });
        return true;
    }

    /* Constants to the right */
    if (is_imm(&ins->src1) &&
        (ins->op == IR_ADD || ins->op == IR_MUL || ins->op == IR_MULHI ||
         ins->op == IR_BIT_AND || ins->op == IR_BIT_OR || ins->op == IR_BIT_XOR)) {
        IROper t = ins->src1; ins->src1 = ins->src2; ins->src2 = t;
    }

    switch (ins->op) {
    case IR_ADD:     return simplify_add(a, ins);
    case IR_SUB:     return simplify_sub(a, ins);
    case IR_MUL:     return simplify_mul(a, ins);
    case IR_SHL:
    case IR_SHR:     return simplify_shift(a, ins);
    case IR_BIT_AND: case IR_BIT_OR:
    case IR_BIT_XOR: return simplify_bits(a, ins);
    case IR_NEG:     return simplify_neg(a, ins);
    case IR_DIV:     return simplify_div(a, ins);
    case IR_MOD:     return simplify_mod(a, ins);
    case IR_LOG_NOT: return simplify_not(a, ins);
    case IR_SEXT:
    case IR_ZEXT:    return simplify_extend(a, ins);
    case IR_TRUNC:   return simplify_trunc(a, ins);
    case IR_CMP_EQ: case IR_CMP_NE: case IR_CMP_LT: case IR_CMP_LE:
    case IR_CMP_GT:
    case IR_CMP_GE:  return simplify_cmp(a, ins);
    case IR_JZ:
    case IR_JNZ: {
        IRInstr cond = def_of(a, &ins->src1);
        if (cond.op != IR_LOG_NOT) return false;
        ins->op   = ins->op == IR_JZ ? IR_JNZ : IR_JZ;
        ins->src1 = cond.src1;
        return true;
    }
    default: return false;
    }
}

static void simplify(Arith *a, IRInstr *ins)
{
    enum { MAX_ROUNDS = 32 };   /* every step makes the instruction simpler */
    for (int i = 0; i < MAX_ROUNDS && simplify_step(a, ins); i++) { }
}

/* ═════════════════════════════════════════════════════════════
 * Division by constants
 * ═════════════════════════════════════════════════════════════ */

/* floor(n / d) = floor(n * mul / 2^shift) for 0 <= n <= max, where d is not a
 * power of 2.
 *
 * mul is 2^shift / d, rounded up: mul * d = 2^shift + e with 0 < e < d.  Then
 * n * mul / 2^shift = n / d + n * e / (d * 2^shift), which is too large by less
 * than 1 / d if n * e < 2^shift.  An n / d cannot reach the next integer with
 * less than 1 / d.
 *
 * For a negative number -n, floor(-n * mul / 2^shift) is one too small: the
 * exact value lies above n / d, but not above the next integer.  Adding 1 to
 * it rounds towards zero as a division does. */
typedef struct { UInt128 mul; int shift; } Magic;

static Magic find_magic(uint64_t d, uint64_t max)
{
    for (int s = 0; s < 127; s++) {
        UInt128 pow = (UInt128)1 << s, mul = pow / d + 1;
        UInt128 e = mul * d - pow;
        if (max <= (pow - 1) / e) return (Magic){ mul, s };
    }
    UInt128 pow = (UInt128)1 << 127;
    return (Magic){ pow / d + 1, 127 };
}

/* Is n * mul below 2^bits for all n up to max? */
static bool product_fits(UInt128 mul, uint64_t max, int bits)
{
    return mul >> 64 == 0 && (mul * max) >> bits == 0;
}

/* The upper half of x * mul / 2^(shift - 64) */
static IROper emit_mul_high(Arith *a, IROper x, Magic m, bool is_unsigned)
{
    if (m.shift < 64) {
        m.mul <<= 64 - m.shift;
        m.shift = 64;
    }
    IROper high = emit_imm(a, IR_MULHI, x, (int64_t)(uint64_t)m.mul, is_unsigned);
    /* As a number with a sign, mul was 2^64 too small */
    if (!is_unsigned && (uint64_t)m.mul >> 63)
        high = emit(a, IR_ADD, 8, high, x, 0);
    return emit_imm(a, IR_SHR, high, m.shift - 64, is_unsigned);
}

/* x / d for 0 <= x <= max */
static IROper unsigned_quotient(Arith *a, IROper x, uint64_t d, uint64_t max)
{
    bool wide = is_wide(&x);
    if (d > max) return imm(0, wide);
    if (is_power_of_2(d)) return emit_imm(a, IR_SHR, x, low_zeros(d), 1);
    if (d > max / 2) {          /* 0 or 1 */
        IROper reached = emit(a, IR_CMP_GE, 1, x, imm((int64_t)d, wide), 1);
        return wide ? emit_convert(a, IR_ZEXT, 8, reached, 1) : reached;
    }

    Magic m = find_magic(d, max);
    if (product_fits(m.mul, max, width(wide)))
        return emit_imm(a, IR_SHR, emit_imm(a, IR_MUL, x, (int64_t)m.mul, 0),
                        m.shift, 1);
    if (!wide) {
        IROper x8 = emit_convert(a, IR_ZEXT, 8, x, 4);
        IROper q = product_fits(m.mul, max, 64)
                 ? emit_imm(a, IR_SHR, emit_imm(a, IR_MUL, x8, (int64_t)m.mul, 0),
                            m.shift, 1)
                 : emit_mul_high(a, x8, m, true);
        return emit_convert(a, IR_TRUNC, 4, q, 0);
    }
    if (m.mul >> 64 == 0) return emit_mul_high(a, x, m, true);

    /* mul has 65 bits.  Shift first if that helps. */
    int k = low_zeros(d);
    if (k > 0)
        return unsigned_quotient(a, emit_imm(a, IR_SHR, x, k, 1), d >> k, max >> k);
    /* x * 2^64 is added to the product, with half of it: the sum of x and the
     * upper half may need 65 bits. */
    IROper high = emit_imm(a, IR_MULHI, x, (int64_t)(uint64_t)m.mul, 1);
    IROper half = emit_imm(a, IR_SHR, emit(a, IR_SUB, 8, x, high, 0), 1, 1);
    return emit_imm(a, IR_SHR, emit(a, IR_ADD, 8, half, high, 0), m.shift - 65, 1);
}

/* What has to be added to x before x >> k rounds towards zero: 2^k - 1 for
 * negative numbers, 0 for others */
static IROper emit_bias(Arith *a, IROper x, int k)
{
    int bits = width(is_wide(&x));
    if (k == 1) return emit_imm(a, IR_SHR, x, bits - 1, 1);
    IROper sign = emit_imm(a, IR_SHR, x, bits - 1, 0);
    if (k <= 31) return emit_imm(a, IR_BIT_AND, sign, ((int64_t)1 << k) - 1, 0);
    return emit_imm(a, IR_SHR, sign, bits - k, 1);
}

/* x rounded towards zero to a multiple of 2^k */
static IROper emit_round(Arith *a, IROper x, int k)
{
    IROper sum = emit(a, IR_ADD, is_wide(&x) ? 8 : 4, x, emit_bias(a, x, k), 0);
    return emit_imm(a, IR_BIT_AND, sum, (int64_t)(UINT64_MAX << k), 0);
}

/* x / d for numbers with a sign.  r: the values x can have */
static IROper signed_quotient(Arith *a, IROper x, int64_t d, SSARange r)
{
    bool     wide = is_wide(&x);
    int      bits = width(wide), size = wide ? 8 : 4;
    uint64_t ad   = d < 0 ? 0 - (uint64_t)d : (uint64_t)d;
    uint64_t max  = largest_magnitude(r);

    if (is_power_of_2(ad)) {
        int k = low_zeros(ad);
        if (k == bits - 1) {    /* only the smallest number is that large */
            IROper q = emit(a, IR_CMP_EQ, 1, x, imm(d, wide), 0);
            return wide ? emit_convert(a, IR_ZEXT, 8, q, 1) : q;
        }
        IROper sum = emit(a, IR_ADD, size, x, emit_bias(a, x, k), 0);
        IROper q = emit_imm(a, IR_SHR, sum, k, 0);
        return d < 0 ? emit(a, IR_NEG, size, q, (IROper){ 0 }, 0) : q;
    }

    Magic  m = find_magic(ad, max);
    IROper q;
    if (product_fits(m.mul, max, bits - 1)) {
        q = emit_imm(a, IR_SHR, emit_imm(a, IR_MUL, x, (int64_t)m.mul, 0), m.shift, 0);
    } else if (wide) {
        q = emit_mul_high(a, x, m, false);
    } else {                    /* mul < 2^32 and max <= 2^31 */
        IROper x8 = emit_convert(a, IR_SEXT, 8, x, 4);
        q = emit_imm(a, IR_MUL, x8, (int64_t)m.mul, 0);
        q = emit_convert(a, IR_TRUNC, 4, emit_imm(a, IR_SHR, q, m.shift, 0), 0);
    }
    /* Add 1 if x is negative, which is also the way to change the sign */
    if (d > 0)
        return emit(a, IR_ADD, size, q, emit_imm(a, IR_SHR, x, bits - 1, 1), 0);
    return emit(a, IR_SUB, size, emit_imm(a, IR_SHR, x, bits - 1, 0), q, 0);
}

/* x: src1 of the division as a whole register */
static IROper quotient(Arith *a, const IRInstr *ins, IROper x)
{
    SSARange r = range_of(a, &ins->src1);
    if (ins->extra)
        return unsigned_quotient(a, x, divisor(ins), largest_unsigned(r, is_wide(&x)));
    return signed_quotient(a, x, ins->src2.imm, r);
}

static IROper remainder_of(Arith *a, const IRInstr *ins, IROper x)
{
    uint64_t d = divisor(ins);
    IROper   down = !ins->extra && is_power_of_2(d)
                  ? emit_round(a, x, low_zeros(d))
                  : emit(a, IR_MUL, x.size, quotient(a, ins, x), ins->src2, 0);
    return emit(a, IR_SUB, x.size, x, down, 0);
}

/* Is the quotient of the same numbers needed anyway? */
static bool needs_quotient(Arith *a, const IRInstr *mod)
{
    const SSAFunc *sf = a->sf;
    for (int b = 0; b < sf->block_count; b++) {
        for (int i = sf->blocks[b].instr_start; i < sf->blocks[b].instr_end; i++) {
            const IRInstr *ins = &sf->ir_func->instrs[i];
            if ((ins->op != IR_DIV && ins->op != IR_MOD) || !is_imm(&ins->src2) ||
                !same_temp(&ins->src1, &mod->src1) ||
                same_temp(&ins->dest, &mod->dest) || divisor(ins) != divisor(mod))
                continue;
            if (ins->op == IR_MOD ||
                !ssa_is_multiple(&a->defs, &ins->src1, ins->src2.imm,
                                 mod->extra != 0, b))
                return true;
        }
    }
    return false;
}

/* x % d == 0 or != 0 for an odd d, without the quotient.
 *
 * Multiplying by an odd number only changes the order of all 2^bits numbers.
 * The inverse of d takes n * d to n, so the multiples of d are exactly those
 * x for which x * inverse is a possible quotient: at most max / d if unsigned,
 * and between -(max / d) and max / d with a sign. */
static bool test_multiple(Arith *a, const IRInstr *ins)
{
    IRInstr mod;
    if (ins->src2.imm != 0 || !set_by(a, &ins->src1, IR_MOD, &mod) ||
        !only_use(a, &ins->src1) || mod.src1.kind != OPER_TEMP)
        return false;
    uint64_t d = divisor(&mod);
    if (d <= 1 || !(d & 1) || needs_quotient(a, &mod)) return false;

    bool     wide = is_wide(&ins->src1);
    uint64_t max = mod.extra ? wide ? UINT64_MAX : UINT32_MAX : (uint64_t)largest(wide);
    uint64_t limit = max / d;
    IROper   q = emit_imm(a, IR_MUL, mod.src1, (int64_t)inverse(d), 0);
    if (!mod.extra) {
        q = emit_imm(a, IR_ADD, q, (int64_t)limit, 0);
        limit *= 2;
    }
    IRInstr test = *ins;
    become(&test, ins->op == IR_CMP_EQ ? IR_CMP_LE : IR_CMP_GT, q,
           imm((int64_t)limit, wide), 1);
    append(a, &test);
    return true;
}

/* Replace an instruction by several cheaper ones.  Returns false if it is one
 * that stays as it is. */
static bool lower(Arith *a, const IRInstr *ins)
{
    if (!is_imm(&ins->src2) || ins->src1.kind != OPER_TEMP) return false;
    if (ins->op == IR_CMP_EQ || ins->op == IR_CMP_NE) return test_multiple(a, ins);

    IRInstr div = { .op = IR_NOP };
    if (ins->op == IR_DIV || ins->op == IR_MOD) {
        if (divisor(ins) <= 1) return false;    /* may stop the program */
    } else if (ins->op != IR_MUL || !set_by(a, &ins->src1, IR_DIV, &div) ||
               div.src2.imm != ins->src2.imm || div.extra ||
               !is_power_of_2(divisor(&div))) {
        return false;
    }

    IROper x = div.op == IR_DIV ? div.src1 : ins->src1;
    x.size = is_wide(&x) ? 8 : 4;
    count_use(a, &x, 1);    /* the parts must not take its definition apart */
    IROper r = ins->op == IR_DIV ? quotient(a, ins, x)
             : ins->op == IR_MOD ? remainder_of(a, ins, x)
             : emit_round(a, x, low_zeros(divisor(&div)));  /* v / c * c */
    count_use(a, &x, -1);

    IRInstr copy = *ins;
    make_copy(&copy, r);
    append(a, &copy);
    return true;
}

/* ═════════════════════════════════════════════════════════════
 * Passes
 * ═════════════════════════════════════════════════════════════ */

/* Call visit for every instruction, which places what replaces it */
static void rewrite(Arith *a, SSAFunc *sf, void (*visit)(Arith *a, IRInstr *ins))
{
    IRFunc *fn = sf->ir_func;
    a->sf = sf;
    ssa_defs_init(&a->defs, sf);
    a->uses_cap = sf->ssa_temp_count;
    a->uses = (int *)xcalloc((size_t)a->uses_cap + 1, sizeof(int));
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op != IR_NOP) count_uses(a, &fn->instrs[i], 1);
    for (int b = 0; b < sf->block_count; b++)
        for (int p = 0; p < sf->blocks[b].phi_count; p++) {
            const SSAPhi *phi = &sf->blocks[b].phis[p];
            for (int k = 0; k < phi->arg_count && !phi->eliminated; k++)
                if (phi->args[k] >= 0) a->uses[phi->args[k]]++;
        }

    int *start = (int *)xmalloc(((size_t)sf->block_count + 1) * sizeof(int));
    for (int b = 0; b < sf->block_count; b++) {
        const SSABlock *blk = &sf->blocks[b];
        start[b] = a->count;
        a->block = b;
        for (int i = blk->instr_start; i < blk->instr_end; i++) {
            IRInstr ins = fn->instrs[i];
            if (ins.op == IR_NOP) continue;
            a->loc = ins.loc;
            count_uses(a, &ins, -1);
            visit(a, &ins);
        }
    }
    start[sf->block_count] = a->count;
    for (int b = 0; b < sf->block_count; b++) {
        sf->blocks[b].instr_start = start[b];
        sf->blocks[b].instr_end   = start[b + 1];
    }

    fn->instrs = (IRInstr *)arena_alloc(sf->arena,
                                        ((size_t)a->count + 1) * sizeof(IRInstr));
    if (a->count > 0)
        memcpy(fn->instrs, a->out, (size_t)a->count * sizeof(IRInstr));
    fn->instr_count = a->count;
    fn->instr_cap   = a->count + 1;

    free(start);
    free(a->out);
    free(a->uses);
    ssa_defs_free(&a->defs);
}

/* ═════════════════════════════════════════════════════════════
 * Indices
 *
 * A constant that is part of an index goes into the address, where it costs
 * nothing: a[i + 1] is the element after a[i].
 *
 * The parts without the constant must not be negative, and no part may wrap
 * around: either the instruction says so (IR_IN_RANGE), or the ranges do.  Only
 * for x + c as the whole index it is enough that x is not negative: if it wraps
 * around, the index was not valid anyway.
 * ═════════════════════════════════════════════════════════════ */

#define MAX_OFFSET (1 << 20)

/* Is the result of x + y, x * factor or x << factor never negative, and exact? */
static bool stays_in_range(Arith *a, const IRInstr *ins)
{
    if (ins->extra == IR_IN_RANGE) return true;
    SSARange x = range_of(a, &ins->src1), y = range_of(a, &ins->src2);
    if (x.lo < 0 || y.lo < 0) return false;
    int64_t most = INT32_MAX;
    switch (ins->op) {
    case IR_ADD: return x.hi + y.hi <= most;
    case IR_MUL: return y.hi == 0 || x.hi <= most / y.hi;
    default:     return y.hi < 31 && x.hi <= most >> y.hi;
    }
}

/* The operand without the constants in it, *c is what they add to it */
static IROper split_offset(Arith *a, IROper op, int64_t *c, int depth)
{
    IRInstr def = def_of(a, &op);
    if (depth == 0 || op.size != 4 || def.dest.size != 4) return op;

    if (def.op == IR_ADD && is_imm(&def.src2)) {
        IROper x = def.src1;
        if (x.kind != OPER_TEMP || x.size != 4 || def.src2.imm > MAX_OFFSET ||
            def.src2.imm < -MAX_OFFSET)
            return op;
        if (def.extra != IR_IN_RANGE && range_of(a, &x).lo < 0) return op;
        /* Both values would be needed at the same time, instead of one */
        if (!only_use(a, &op) && a->uses[x.temp_id] == 1) return op;
        *c = def.src2.imm;
        int64_t more = 0;
        x = split_offset(a, x, &more, depth - 1);
        *c += more;
        return x;
    }

    int64_t c1 = 0, c2 = 0;
    if (def.op == IR_ADD && def.src2.kind == OPER_TEMP) {
        if (!stays_in_range(a, &def)) return op;
        IROper x = split_offset(a, def.src1, &c1, depth - 1);
        IROper y = split_offset(a, def.src2, &c2, depth - 1);
        if (c1 == 0 && c2 == 0) return op;
        *c = c1 + c2;
        return emit(a, IR_ADD, 4, x, y, IR_IN_RANGE);
    }
    if ((def.op == IR_MUL || def.op == IR_SHL) && is_imm(&def.src2)) {
        int64_t factor = def.op == IR_MUL ? def.src2.imm : (int64_t)1 << def.src2.imm;
        IROper  x = split_offset(a, def.src1, &c1, depth - 1);
        if (c1 == 0 || factor <= 0 || factor > MAX_OFFSET || !stays_in_range(a, &def))
            return op;
        *c = c1 * factor;
        return emit(a, def.op, 4, x, def.src2, IR_IN_RANGE);
    }
    return op;
}

static void simplify_access(Arith *a, IRInstr *ins)
{
    IROper *index = ins->op == IR_INDEX_LOAD  ? &ins->src2
                  : ins->op == IR_INDEX_STORE ? &ins->src1 : NULL;
    if (!index || index->kind != OPER_TEMP) return;
    int     scale = ins->scale ? ins->scale : ins->extra & 0xFF;
    int64_t c = 0;
    IROper  rest = split_offset(a, *index, &c, 4);
    int64_t disp = ins->disp + c * scale;
    if (scale == 0 || c == 0 || disp != (int32_t)disp) return;
    *index    = rest;
    ins->disp = (int)disp;
}

static void visit_arith(Arith *a, IRInstr *ins)
{
    simplify_access(a, ins);
    simplify(a, ins);
    place(a, ins);
}

void ssa_arith(SSAFunc *sf)
{
    Arith a = { 0 };
    rewrite(&a, sf, visit_arith);
}

/* Add dest = x op y as it is */
static IROper put(Arith *a, IROpcode op, IROper dest, IROper x, IROper y)
{
    append(a, &(IRInstr){ .op = op, .dest = dest, .src1 = x, .src2 = y, .loc = a->loc });
    return dest;
}

/* x * 3, x * 5 and x * 9 are a single LEA */
static bool is_lea_factor(uint64_t c) { return c == 3 || c == 5 || c == 9; }

/* Two cheap instructions are faster than a multiplication, which takes 3
 * cycles. */
static void visit_mul(Arith *a, IRInstr *ins)
{
    if (ins->op != IR_MUL || !is_imm(&ins->src2) || ins->src1.kind != OPER_TEMP) {
        append(a, ins);
        return;
    }
    IROper   x = ins->src1, dest = ins->dest, none = { 0 };
    bool     wide = is_wide(&dest), negative = ins->src2.imm < 0;
    uint64_t c = (uint64_t)ins->src2.imm;
    if (negative) c = 0 - c;
    if (!wide) c = (uint32_t)c;
    if (c <= 1 || (!negative && is_lea_factor(c))) {
        append(a, ins);
        return;
    }

    int k = low_zeros(c);
    if (negative) {
        if (is_power_of_2(c))
            put(a, IR_NEG, dest,
                put(a, IR_SHL, new_temp(a, dest.size), x, imm(k, wide)), none);
        else if (is_lea_factor(c))
            put(a, IR_NEG, dest,
                put(a, IR_MUL, new_temp(a, dest.size), x, imm((int64_t)c, wide)), none);
        else append(a, ins);
        return;
    }
    if (is_power_of_2(c)) {
        put(a, IR_SHL, dest, x, imm(k, wide));
        return;
    }
    if (is_power_of_2(c - 1)) {
        put(a, IR_ADD, dest,
            put(a, IR_SHL, new_temp(a, dest.size), x, imm(low_zeros(c - 1), wide)), x);
        return;
    }
    if (c != UINT64_MAX && is_power_of_2(c + 1) && low_zeros(c + 1) < width(wide)) {
        put(a, IR_SUB, dest,
            put(a, IR_SHL, new_temp(a, dest.size), x, imm(low_zeros(c + 1), wide)), x);
        return;
    }
    if (is_lea_factor(c >> k)) {
        put(a, IR_SHL, dest,
            put(a, IR_MUL, new_temp(a, dest.size), x, imm((int64_t)(c >> k), wide)),
            imm(k, wide));
        return;
    }
    for (uint64_t f = 3; f <= 9; f++) {
        if (is_lea_factor(f) && c % f == 0 && is_lea_factor(c / f)) {
            put(a, IR_MUL, dest,
                put(a, IR_MUL, new_temp(a, dest.size), x, imm((int64_t)f, wide)),
                imm((int64_t)(c / f), wide));
            return;
        }
    }
    append(a, ins);
}

void ssa_expand_mul(SSAFunc *sf)
{
    Arith a = { 0 };
    rewrite(&a, sf, visit_mul);
}
