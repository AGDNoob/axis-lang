/*
 * axis_asm.h – Encoder for the x86-64 instructions that AXIS uses.
 *
 * Every function appends one instruction to a code buffer.  The second operand
 * of most instructions may be a register or a memory location, so there is one
 * type for both: RM.
 */
#ifndef AXIS_ASM_H
#define AXIS_ASM_H

#include "axis_common.h"

/* ═════════════════════════════════════════════════════════════
 * Code buffer – growable byte array for emitted machine code
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    uint8_t *data;
    int      len;
    int      cap;
} CodeBuf;

void code_init(CodeBuf *cb);
void code_u8(CodeBuf *cb, int v);
void code_u32(CodeBuf *cb, uint32_t v);
void code_u64(CodeBuf *cb, uint64_t v);
void code_patch32(CodeBuf *cb, int offset, uint32_t v);

/* ═════════════════════════════════════════════════════════════
 * Operands
 * ═════════════════════════════════════════════════════════════ */

enum {
    RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI,
    R8,  R9,  R10, R11, R12, R13, R14, R15,
    REG_COUNT,
    NO_REG = -1
};

/* A register, or the memory at base + index * scale + disp */
typedef struct {
    bool is_mem;
    int  reg;               /* the register, or the base register */
    int  index;             /* NO_REG or the index register, never RSP */
    int  scale;             /* 1, 2, 4 or 8 */
    int  disp;
} RM;

static inline RM rm_reg(int reg)
{
    RM r = { false, reg, NO_REG, 1, 0 };
    return r;
}

static inline RM rm_mem(int base, int disp)
{
    RM r = { true, base, NO_REG, 1, disp };
    return r;
}

/* ═════════════════════════════════════════════════════════════
 * Instructions
 *
 * 'wide' selects the 64-bit form, otherwise the instruction works on 32 bits
 * and clears the upper half of its destination register.
 * ═════════════════════════════════════════════════════════════ */

typedef enum {
    ALU_ADD, ALU_OR, ALU_ADC, ALU_SBB, ALU_AND, ALU_SUB, ALU_XOR, ALU_CMP
} AluOp;

typedef enum { ROTATE_LEFT = 0, SHIFT_LEFT = 4, SHIFT_RIGHT = 5, SHIFT_ARITH = 7 } ShiftOp;

/* Operations with one operand; the last four use RDX:RAX */
typedef enum {
    UNARY_NOT = 2, UNARY_NEG = 3,
    UNARY_MUL = 4, UNARY_IMUL = 5, UNARY_DIV = 6, UNARY_IDIV = 7
} UnaryOp;

/* Condition codes; flipping the lowest bit gives the opposite condition */
typedef enum {
    CC_B = 0x2, CC_AE = 0x3, CC_E = 0x4, CC_NE = 0x5, CC_BE = 0x6, CC_A = 0x7,
    CC_L = 0xC, CC_GE = 0xD, CC_LE = 0xE, CC_G  = 0xF
} CondCode;

void asm_mov(CodeBuf *cb, int dst, int src, bool wide);
/* keep_flags: do not use 'xor' for zero */
void asm_mov_imm(CodeBuf *cb, int dst, int64_t v, bool keep_flags);
/* Extend the low 'size' bytes of src; a sign extension goes up to 32 bits, or
 * 64 with wide, and a zero extension always fills the whole register. */
void asm_extend(CodeBuf *cb, int dst, RM src, int size, bool sign, bool wide);
void asm_store(CodeBuf *cb, RM dst, int src, int size);
void asm_store_imm(CodeBuf *cb, RM dst, int32_t v, int size);
void asm_lea(CodeBuf *cb, int dst, RM src, bool wide);
/* lea dst, [rip + ...]; returns the position of the offset to fill in */
int  asm_lea_rip(CodeBuf *cb, int dst);

void asm_alu(CodeBuf *cb, AluOp op, int dst, RM src, bool wide);
void asm_alu_store(CodeBuf *cb, AluOp op, RM dst, int src, bool wide);
/* size: 1, 4 or 8 bytes */
void asm_alu_imm(CodeBuf *cb, AluOp op, RM dst, int32_t v, int size);
void asm_test(CodeBuf *cb, RM a, int b, bool wide);
void asm_test_imm(CodeBuf *cb, RM a, int32_t v, bool wide);
void asm_imul(CodeBuf *cb, int dst, RM src, bool wide);
void asm_imul_imm(CodeBuf *cb, int dst, RM src, int32_t v, bool wide);
void asm_unary(CodeBuf *cb, UnaryOp op, RM x, bool wide);
void asm_shift(CodeBuf *cb, ShiftOp op, RM x, int count, bool wide);
void asm_shift_cl(CodeBuf *cb, ShiftOp op, RM x, bool wide);
void asm_cdq(CodeBuf *cb, bool wide);
void asm_xchg(CodeBuf *cb, int a, int b);

void asm_setcc(CodeBuf *cb, CondCode cc, int dst);
void asm_cmov(CodeBuf *cb, CondCode cc, int dst, RM src, bool wide);

void asm_push(CodeBuf *cb, int reg);
void asm_pop(CodeBuf *cb, int reg);
void asm_ret(CodeBuf *cb);
/* Jumps and calls with an offset of 32 bits; return its position */
void asm_jmp_reg(CodeBuf *cb, int r);
int  asm_jmp(CodeBuf *cb);
int  asm_jcc(CodeBuf *cb, CondCode cc);
int  asm_call(CodeBuf *cb);
/* rep movsq / rep stosq */
void asm_rep_movs(CodeBuf *cb);
void asm_rep_stos(CodeBuf *cb);
/* Instructions without effect that take up 'size' bytes */
void asm_nop(CodeBuf *cb, int size);

#endif /* AXIS_ASM_H */
