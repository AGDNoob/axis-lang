/*
 * irfold.c – Compile-time evaluation of integer IR operations.
 *
 * The one place that knows what the generated code computes.  Every pass that
 * folds constants asks here, so a folded result always equals the run-time one.
 *
 * Immediates are kept in a canonical form: values of 1 and 2 bytes are extended
 * according to their type, 4-byte values are sign-extended from bit 31 (for
 * signed and unsigned types alike), 8-byte values are the plain bit pattern.
 */

#include "axis_ir.h"

int64_t ir_canon(int64_t v, int size, bool is_unsigned)
{
    switch (size) {
    case 1:  return is_unsigned ? (int64_t)(uint8_t)v  : (int64_t)(int8_t)v;
    case 2:  return is_unsigned ? (int64_t)(uint16_t)v : (int64_t)(int16_t)v;
    case 4:  return (int64_t)(int32_t)v;
    default: return v;
    }
}

int64_t ir_extend(int64_t v, int size, bool is_unsigned)
{
    if (size == 4 && is_unsigned) return (int64_t)(uint32_t)v;
    return ir_canon(v, size, is_unsigned);
}

/* The upper half of the 128-bit product */
static int64_t mul_high(int64_t a, int64_t b, bool is_unsigned)
{
    __extension__ typedef __int128 Int128;
    __extension__ typedef unsigned __int128 UInt128;
    if (is_unsigned)
        return (int64_t)(((UInt128)(uint64_t)a * (uint64_t)b) >> 64);
    return (int64_t)(((Int128)a * b) >> 64);
}

bool ir_fold_binary(IROpcode op, int64_t a, int64_t b, int size,
                    bool is_unsigned, int64_t *out)
{
    /* The CPU computes in 32 or 64 bits; smaller types use 32 */
    bool     wide = size > 4;
    uint64_t ua = wide ? (uint64_t)a : (uint32_t)a;
    uint64_t ub = wide ? (uint64_t)b : (uint32_t)b;
    int64_t  sa = wide ? a : (int32_t)a;
    int64_t  sb = wide ? b : (int32_t)b;
    int      count = (int)(ub & (wide ? 63 : 31));
    int64_t  r;

    switch (op) {
    case IR_ADD:     r = (int64_t)(ua + ub); break;
    case IR_SUB:     r = (int64_t)(ua - ub); break;
    case IR_MUL:     r = (int64_t)(ua * ub); break;
    case IR_MULHI:
        if (!wide) return false;
        r = mul_high(a, b, is_unsigned);
        break;
    case IR_BIT_AND: r = (int64_t)(ua & ub); break;
    case IR_BIT_OR:  r = (int64_t)(ua | ub); break;
    case IR_BIT_XOR: r = (int64_t)(ua ^ ub); break;
    case IR_SHL:     r = (int64_t)(ua << count); break;
    case IR_SHR:     r = is_unsigned ? (int64_t)(ua >> count) : sa >> count; break;
    case IR_ROL:
        r = count == 0 ? (int64_t)ua
                       : (int64_t)(ua << count | ua >> ((wide ? 64 : 32) - count));
        break;

    case IR_DIV:
    case IR_MOD:
        if (ub == 0) return false;      /* stops the program at run time */
        if (!is_unsigned && sb == -1)   /* the smallest number stays the same */
            r = op == IR_DIV ? (int64_t)(0 - ua) : 0;
        else if (op == IR_DIV)
            r = is_unsigned ? (int64_t)(ua / ub) : sa / sb;
        else
            r = is_unsigned ? (int64_t)(ua % ub) : sa % sb;
        break;

    case IR_CMP_EQ: *out = ua == ub; return true;
    case IR_CMP_NE: *out = ua != ub; return true;
    case IR_CMP_LT: *out = is_unsigned ? ua <  ub : sa <  sb; return true;
    case IR_CMP_LE: *out = is_unsigned ? ua <= ub : sa <= sb; return true;
    case IR_CMP_GT: *out = is_unsigned ? ua >  ub : sa >  sb; return true;
    case IR_CMP_GE: *out = is_unsigned ? ua >= ub : sa >= sb; return true;

    default: return false;
    }
    *out = wide ? r : (int64_t)(int32_t)r;
    return true;
}

bool ir_fold_unary(IROpcode op, int64_t v, int from_size, int size, int64_t *out)
{
    switch (op) {
    case IR_MOV:
    case IR_LOAD_IMM: *out = v; return true;
    case IR_NEG:
        *out = size > 4 ? (int64_t)(0 - (uint64_t)v)
                        : (int64_t)(int32_t)(0 - (uint32_t)v);
        return true;
    case IR_LOG_NOT:
        *out = (from_size > 4 ? v : (int64_t)(int32_t)v) == 0;
        return true;
    /* Conversions: from_size is the width that gets extended */
    case IR_SEXT:
        *out = ir_extend(v, from_size, false);
        return true;
    case IR_ZEXT:
        *out = ir_extend(v, from_size, true);
        if (size <= 4) *out = (int64_t)(int32_t)*out;
        return true;
    case IR_TRUNC:
        *out = (int64_t)(int32_t)v;
        return true;
    default:
        return false;
    }
}

bool ir_fold_instr(const IRInstr *ins, int64_t a, int64_t b, int64_t *out)
{
    if (ins->src2.kind == OPER_NONE) {
        bool extends = ins->op == IR_SEXT || ins->op == IR_ZEXT;
        return ir_fold_unary(ins->op, a, extends ? ins->extra : ins->src1.size,
                             ins->dest.size, out);
    }
    /* Comparisons work on the width of their operands */
    bool is_cmp = ins->op >= IR_CMP_EQ && ins->op <= IR_CMP_GE;
    return ir_fold_binary(ins->op, a, b, is_cmp ? ins->src1.size : ins->dest.size,
                          ins->extra != 0, out);
}
