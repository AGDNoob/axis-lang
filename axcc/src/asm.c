/*
 * asm.c – Encoder for the x86-64 instructions that AXIS uses.
 *
 * Encoding reference:
 *   [66] [REX] opcode ModRM [SIB] [disp8 / disp32] [imm]
 *   REX   = 0x40 | W(3) R(2) X(1) B(0)
 *   ModRM = mod(7:6) reg(5:3) rm(2:0)
 *   SIB   = scale(7:6) index(5:3) base(2:0)
 */
#include "axis_asm.h"

/* ── Code buffer ──────────────────────────────────────────── */

void code_init(CodeBuf *cb)
{
    cb->cap  = 4096;
    cb->len  = 0;
    cb->data = (uint8_t *)xmalloc((size_t)cb->cap);
}

static uint8_t *code_grow(CodeBuf *cb, int size)
{
    if (cb->len + size > cb->cap) {
        cb->cap *= 2;
        cb->data = (uint8_t *)xrealloc(cb->data, (size_t)cb->cap);
    }
    uint8_t *p = cb->data + cb->len;
    cb->len += size;
    return p;
}

void code_u8(CodeBuf *cb, int v)       { *code_grow(cb, 1) = (uint8_t)v; }
void code_u32(CodeBuf *cb, uint32_t v) { memcpy(code_grow(cb, 4), &v, 4); }
void code_u64(CodeBuf *cb, uint64_t v) { memcpy(code_grow(cb, 8), &v, 8); }

void code_patch32(CodeBuf *cb, int offset, uint32_t v)
{
    assert(offset >= 0 && offset + 4 <= cb->len);
    memcpy(&cb->data[offset], &v, 4);
}

/* ── Prefixes, opcode and operands ────────────────────────── */

enum {
    F_WIDE    = 1,          /* 64-bit operation */
    F_WORD    = 2,          /* 16-bit operation */
    F_BYTE_R  = 4,          /* reg is a byte register */
    F_BYTE_RM = 8           /* so is rm */
};

static bool fits_i8(int64_t v) { return v >= -128 && v <= 127; }

static void emit_disp(CodeBuf *cb, int mod, int disp)
{
    if (mod == 1) code_u8(cb, disp);
    if (mod == 2) code_u32(cb, (uint32_t)disp);
}

/* One instruction up to its operands.  Opcodes above 0xFF start with 0F. */
static void emit_op(CodeBuf *cb, int opcode, int reg, RM rm, int flags)
{
    if (flags & F_WORD) code_u8(cb, 0x66);

    int rex = (flags & F_WIDE ? 8 : 0) | (reg > 7 ? 4 : 0) |
              (rm.is_mem && rm.index > 7 ? 2 : 0) | (rm.reg > 7 ? 1 : 0);
    /* Without a REX prefix, the byte registers 4 to 7 are AH to BH */
    if (rex || ((flags & F_BYTE_R) && reg > 3) ||
        ((flags & F_BYTE_RM) && !rm.is_mem && rm.reg > 3))
        code_u8(cb, 0x40 | rex);

    if (opcode > 0xFF) code_u8(cb, 0x0F);
    code_u8(cb, opcode & 0xFF);

    int r = (reg & 7) << 3;
    if (!rm.is_mem) {
        code_u8(cb, 0xC0 | r | (rm.reg & 7));
        return;
    }

    int scale = rm.scale == 8 ? 3 : rm.scale == 4 ? 2 : rm.scale == 2 ? 1 : 0;
    if (rm.reg == NO_REG) {         /* index * scale + disp32 */
        code_u8(cb, r | 4);
        code_u8(cb, scale << 6 | (rm.index & 7) << 3 | 5);
        code_u32(cb, (uint32_t)rm.disp);
        return;
    }
    /* RBP and R13 as the base always need a displacement */
    int base = rm.reg & 7;
    int mod  = rm.disp == 0 && base != RBP ? 0 : fits_i8(rm.disp) ? 1 : 2;
    if (rm.index != NO_REG) {
        code_u8(cb, mod << 6 | r | 4);
        code_u8(cb, scale << 6 | (rm.index & 7) << 3 | base);
    } else {
        code_u8(cb, mod << 6 | r | base);
        if (base == RSP) code_u8(cb, 0x24);
    }
    emit_disp(cb, mod, rm.disp);
}

static int wide_flag(bool wide) { return wide ? F_WIDE : 0; }

/* ── Moves ────────────────────────────────────────────────── */

void asm_mov(CodeBuf *cb, int dst, int src, bool wide)
{
    emit_op(cb, 0x89, src, rm_reg(dst), wide_flag(wide));
}

void asm_mov_imm(CodeBuf *cb, int dst, int64_t v, bool keep_flags)
{
    if (v == 0 && !keep_flags) {
        emit_op(cb, 0x31, dst, rm_reg(dst), 0);
    } else if (v >= 0 && v <= 0xFFFFFFFFLL) {
        if (dst > 7) code_u8(cb, 0x41);
        code_u8(cb, 0xB8 | (dst & 7));
        code_u32(cb, (uint32_t)v);
    } else if (v >= INT32_MIN && v < 0) {
        emit_op(cb, 0xC7, 0, rm_reg(dst), F_WIDE);      /* sign-extends */
        code_u32(cb, (uint32_t)v);
    } else {
        code_u8(cb, dst > 7 ? 0x49 : 0x48);
        code_u8(cb, 0xB8 | (dst & 7));
        code_u64(cb, (uint64_t)v);
    }
}

void asm_extend(CodeBuf *cb, int dst, RM src, int size, bool sign, bool wide)
{
    if (size >= 8)
        emit_op(cb, 0x8B, dst, src, F_WIDE);
    else if (size == 4 && sign && wide)
        emit_op(cb, 0x63, dst, src, F_WIDE);
    else if (size == 4)
        emit_op(cb, 0x8B, dst, src, 0);
    else
        emit_op(cb, (sign ? 0x1BE : 0x1B6) + (size == 2), dst, src,
                wide_flag(sign && wide) | (size == 1 ? F_BYTE_RM : 0));
}

static int size_flags(int size)
{
    return size == 8 ? F_WIDE : size == 2 ? F_WORD : size == 1 ? F_BYTE_R : 0;
}

void asm_store(CodeBuf *cb, RM dst, int src, int size)
{
    emit_op(cb, size == 1 ? 0x88 : 0x89, src, dst, size_flags(size));
}

void asm_store_imm(CodeBuf *cb, RM dst, int32_t v, int size)
{
    emit_op(cb, size == 1 ? 0xC6 : 0xC7, 0, dst, size_flags(size));
    if (size >= 4) {
        code_u32(cb, (uint32_t)v);
    } else {
        code_u8(cb, v & 0xFF);
        if (size == 2) code_u8(cb, v >> 8 & 0xFF);
    }
}

void asm_lea(CodeBuf *cb, int dst, RM src, bool wide)
{
    emit_op(cb, 0x8D, dst, src, wide_flag(wide));
}

int asm_lea_rip(CodeBuf *cb, int dst)
{
    code_u8(cb, dst > 7 ? 0x4C : 0x48);
    code_u8(cb, 0x8D);
    code_u8(cb, (dst & 7) << 3 | 5);
    code_u32(cb, 0);
    return cb->len - 4;
}

void asm_xchg(CodeBuf *cb, int a, int b)
{
    emit_op(cb, 0x87, a, rm_reg(b), F_WIDE);
}

/* ── Arithmetic ───────────────────────────────────────────── */

void asm_alu(CodeBuf *cb, AluOp op, int dst, RM src, bool wide)
{
    if (src.is_mem) emit_op(cb, op << 3 | 3, dst, src, wide_flag(wide));
    else            emit_op(cb, op << 3 | 1, src.reg, rm_reg(dst), wide_flag(wide));
}

void asm_alu_store(CodeBuf *cb, AluOp op, RM dst, int src, bool wide)
{
    emit_op(cb, op << 3 | 1, src, dst, wide_flag(wide));
}

void asm_alu_imm(CodeBuf *cb, AluOp op, RM dst, int32_t v, int size)
{
    if (size == 1) {
        emit_op(cb, 0x80, op, dst, F_BYTE_RM);
        code_u8(cb, v & 0xFF);
    } else if (fits_i8(v)) {
        emit_op(cb, 0x83, op, dst, wide_flag(size == 8));
        code_u8(cb, v & 0xFF);
    } else if (!dst.is_mem && dst.reg == RAX) {
        if (size == 8) code_u8(cb, 0x48);
        code_u8(cb, op << 3 | 5);
        code_u32(cb, (uint32_t)v);
    } else {
        emit_op(cb, 0x81, op, dst, wide_flag(size == 8));
        code_u32(cb, (uint32_t)v);
    }
}

void asm_test(CodeBuf *cb, RM a, int b, bool wide)
{
    emit_op(cb, 0x85, b, a, wide_flag(wide));
}

/* Only good for comparing the result with zero: the byte form that is used
 * for small constants looks at the lowest byte alone. */
void asm_test_imm(CodeBuf *cb, RM a, int32_t v, bool wide)
{
    if (v >= 0 && v <= 0xFF) {
        if (!a.is_mem && a.reg == RAX) code_u8(cb, 0xA8);
        else emit_op(cb, 0xF6, 0, a, F_BYTE_RM);
        code_u8(cb, v);
    } else {
        emit_op(cb, 0xF7, 0, a, wide_flag(wide));
        code_u32(cb, (uint32_t)v);
    }
}

void asm_imul(CodeBuf *cb, int dst, RM src, bool wide)
{
    emit_op(cb, 0x1AF, dst, src, wide_flag(wide));
}

void asm_imul_imm(CodeBuf *cb, int dst, RM src, int32_t v, bool wide)
{
    emit_op(cb, fits_i8(v) ? 0x6B : 0x69, dst, src, wide_flag(wide));
    if (fits_i8(v)) code_u8(cb, v & 0xFF);
    else            code_u32(cb, (uint32_t)v);
}

void asm_unary(CodeBuf *cb, UnaryOp op, RM x, bool wide)
{
    emit_op(cb, 0xF7, op, x, wide_flag(wide));
}

void asm_shift(CodeBuf *cb, ShiftOp op, RM x, int count, bool wide)
{
    emit_op(cb, count == 1 ? 0xD1 : 0xC1, op, x, wide_flag(wide));
    if (count != 1) code_u8(cb, count);
}

void asm_shift_cl(CodeBuf *cb, ShiftOp op, RM x, bool wide)
{
    emit_op(cb, 0xD3, op, x, wide_flag(wide));
}

void asm_cdq(CodeBuf *cb, bool wide)
{
    if (wide) code_u8(cb, 0x48);
    code_u8(cb, 0x99);
}

void asm_setcc(CodeBuf *cb, CondCode cc, int dst)
{
    emit_op(cb, 0x190 | cc, 0, rm_reg(dst), F_BYTE_RM);
}

void asm_cmov(CodeBuf *cb, CondCode cc, int dst, RM src, bool wide)
{
    emit_op(cb, 0x140 | cc, dst, src, wide_flag(wide));
}

/* ── Control flow ─────────────────────────────────────────── */

void asm_push(CodeBuf *cb, int reg)
{
    if (reg > 7) code_u8(cb, 0x41);
    code_u8(cb, 0x50 | (reg & 7));
}

void asm_pop(CodeBuf *cb, int reg)
{
    if (reg > 7) code_u8(cb, 0x41);
    code_u8(cb, 0x58 | (reg & 7));
}

void asm_ret(CodeBuf *cb) { code_u8(cb, 0xC3); }

void asm_jmp_reg(CodeBuf *cb, int r) { emit_op(cb, 0xFF, 4, rm_reg(r), 0); }

int asm_jmp(CodeBuf *cb)
{
    code_u8(cb, 0xE9);
    code_u32(cb, 0);
    return cb->len - 4;
}

int asm_jcc(CodeBuf *cb, CondCode cc)
{
    code_u8(cb, 0x0F);
    code_u8(cb, 0x80 | cc);
    code_u32(cb, 0);
    return cb->len - 4;
}

int asm_call(CodeBuf *cb)
{
    code_u8(cb, 0xE8);
    code_u32(cb, 0);
    return cb->len - 4;
}

void asm_rep_movs(CodeBuf *cb)
{
    code_u8(cb, 0xF3); code_u8(cb, 0x48); code_u8(cb, 0xA5);
}

void asm_rep_stos(CodeBuf *cb)
{
    code_u8(cb, 0xF3); code_u8(cb, 0x48); code_u8(cb, 0xAB);
}

void asm_nop(CodeBuf *cb, int size)
{
    static const uint8_t nops[9][9] = {
        { 0x90 },
        { 0x66, 0x90 },
        { 0x0F, 0x1F, 0x00 },
        { 0x0F, 0x1F, 0x40, 0x00 },
        { 0x0F, 0x1F, 0x44, 0x00, 0x00 },
        { 0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00 },
        { 0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00 },
        { 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 },
        { 0x66, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 },
    };
    while (size > 0) {
        int n = AXIS_MIN(size, 9);
        memcpy(code_grow(cb, n), nops[n - 1], (size_t)n);
        size -= n;
    }
}
