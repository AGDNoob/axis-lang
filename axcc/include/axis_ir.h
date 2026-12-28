/*
 * axis_ir.h – Three-address-code Intermediate Representation for AXIS.
 *
 * Each function is lowered to a flat list of IR instructions.
 * Operands are virtual (temporaries), immediates, stack offsets, labels,
 * or function/string references.  The x86-64 back-end maps these to
 * physical registers and real stack frames.
 */
#ifndef AXIS_IR_H
#define AXIS_IR_H

#include "axis_common.h"
#include "axis_arena.h"
#include "axis_ast.h"

/* ═════════════════════════════════════════════════════════════
 * IR Opcode
 * ═════════════════════════════════════════════════════════════ */

typedef enum {
    /* ── Move / load ─────────────────────────────────────── */
    IR_NOP,
    IR_MOV,             /* dest = src1                       */
    IR_LOAD_IMM,        /* dest = imm (integer)              */
    IR_LOAD_STR,        /* dest = &strings[src1.imm]         */
    IR_LOAD_VAR,        /* dest = [rbp + src1.stack_off]     */
    IR_STORE_VAR,       /* [rbp + dest.stack_off] = src1     */

    /* ── Arithmetic: operands of 8 bytes for a result of 8 bytes, otherwise
     * operands of up to 4 bytes that are extended to 32 bits ── */
    IR_ADD,             /* dest = src1 + src2                */
    IR_SUB,             /* dest = src1 - src2                */
    IR_MUL,             /* dest = src1 * src2                */
    IR_MULHI,           /* dest = upper 64 bits of the 128-bit product
                         * src1 * src2; only for 8-byte operands */
    IR_DIV,             /* dest = src1 / src2                */
    IR_MOD,             /* dest = src1 % src2                */
    IR_NEG,             /* dest = -src1                      */

    /* ── Bitwise ─────────────────────────────────────────── */
    IR_BIT_AND,         /* dest = src1 & src2                */
    IR_BIT_OR,          /* dest = src1 | src2                */
    IR_BIT_XOR,         /* dest = src1 ^ src2                */
    IR_SHL,             /* dest = src1 << src2               */
    IR_SHR,             /* dest = src1 >> src2 (arithmetic)  */
    IR_ROL,             /* dest = src1 rotated left by the constant src2 */

    /* ── Comparison (result → 0 / 1) ────────────────────── */
    IR_CMP_EQ,          /* dest = (src1 == src2)             */
    IR_CMP_NE,          /* dest = (src1 != src2)             */
    IR_CMP_LT,          /* dest = (src1 <  src2)             */
    IR_CMP_LE,          /* dest = (src1 <= src2)             */
    IR_CMP_GT,          /* dest = (src1 >  src2)             */
    IR_CMP_GE,          /* dest = (src1 >= src2)             */

    /* ── Logical (bool → bool) ───────────────────────────── */
    IR_LOG_NOT,         /* dest = !src1                      */
    /* AND/OR lowered to short-circuit jumps during IR gen   */

    /* ── Control flow ────────────────────────────────────── */
    IR_LABEL,           /* label dest.label_id               */
    IR_JMP,             /* goto dest.label_id                */
    IR_JZ,              /* if src1 == 0  goto dest.label_id  */
    IR_JNZ,             /* if src1 != 0  goto dest.label_id  */

    /* ── Call / return ───────────────────────────────────── */
    IR_ARG,             /* arg[dest.imm] = src1              */
    IR_CALL,            /* dest = call src1.func(nargs=src2) */
    IR_RET,             /* return src1 (src1 may be NONE)    */
    IR_RET_VOID,        /* return (no value)                 */

    /* ── I/O (built-in) ─────────────────────────────────── */
    IR_WRITE,           /* write src1 (dest.imm = newline?), extra = 0 signed
                         * int, 1 str, 2 bool, 3 char, 4 unsigned int */
    IR_READ,            /* dest = read a line: src1.imm = 0 as integer, 1 as
                         * text; 3 = did the last read fail? */

    /* ── Array / field ───────────────────────────────────── */
    IR_INDEX_LOAD,      /* dest = *(src1 + src2 * scale + disp) */
    IR_INDEX_STORE,     /* *(dest + src1 * scale + disp) = src2; size via extra */
    IR_FIELD_LOAD,      /* dest = *(base + offset)           */
    IR_FIELD_STORE,     /* *(base + offset) = src1           */
    IR_LEA,             /* dest = src1 + src2 * scale + disp as an address, with a
                         * stack slot or pointer src1 and an optional index src2;
                         * extra: it is only used for that many bytes from
                         * src1 on, 0 = for the whole object */

    /* ── Array copy / indirect store ────────────────────── */
    IR_MEMCPY,          /* memcpy(dest_addr, src1_addr, src2.imm bytes);
                         * src1 = immediate 0 clears the bytes instead.  Both
                         * places are the same or do not overlap. */
    IR_STORE_IND,       /* *dest = src1  (store src1 through pointer dest, extra=size) */

    /* ── Conversion ──────────────────────────────────────── */
    IR_SEXT,            /* dest = sign-extend the low extra bytes of src1 */
    IR_ZEXT,            /* dest = zero-extend the low extra bytes of src1 */
    IR_TRUNC,           /* dest = low 4 bytes of the 8-byte src1          */

    /* ── Syscall ─────────────────────────────────────────── */
    IR_SYSCALL,         /* syscall with src1.imm args (regs loaded via IR_ARG) */

    /* ── String operations ───────────────────────────────── */
    IR_STR_CONCAT,      /* dest = str_concat(src1, src2)       */
    IR_STR_EQ,          /* dest = str_eq(src1, src2); extra: 0 == eq, 1 == ne */

    /* ── Conditional move ────────────────────────────────── */
    IR_CMOV,            /* if (src2 != 0) dest = src1; extra = cc hint */

    IR_OPCODE_COUNT
} IROpcode;

/* ═════════════════════════════════════════════════════════════
 * IR Operand
 * ═════════════════════════════════════════════════════════════ */

typedef enum {
    OPER_NONE,          /* unused operand slot */
    OPER_TEMP,          /* virtual register: temp_id         */
    OPER_IMM,           /* immediate integer constant        */
    OPER_STACK,         /* stack slot at [rbp + stack_off]   */
    OPER_LABEL,         /* label identifier                  */
    OPER_FUNC,          /* function name (string pointer)    */
    OPER_STR,           /* string table index                */
} IROperKind;

typedef struct {
    IROperKind kind;
    int        size;        /* operand size in bytes (1,2,4,8) */
    union {
        int         temp_id;    /* OPER_TEMP  */
        int64_t     imm;        /* OPER_IMM   */
        int         stack_off;  /* OPER_STACK */
        int         label_id;   /* OPER_LABEL */
        const char *func_name;  /* OPER_FUNC  */
        int         str_idx;    /* OPER_STR   */
    };
} IROper;

/* ═════════════════════════════════════════════════════════════
 * IR Instruction
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    IROpcode op;
    IROper   dest;
    IROper   src1;
    IROper   src2;
    int      extra;         /* misc: elem_size, write-type, etc. */
    int      scale;         /* INDEX_*, LEA: what the index is multiplied by: 1,
                             * 2, 4 or 8; 0 means the element size */
    int      disp;          /* INDEX_*, LEA: bytes added to the address */
    SrcLoc   loc;
} IRInstr;

/* extra of MUL, SHL and ADD: the result is only used as the index of an access,
 * and is right whenever the access is valid.  So the operands and the result
 * are not negative, and nothing wraps around.  Does not hold any more when the
 * operands are replaced by others that wrap. */
#define IR_IN_RANGE  1

/* extra of STORE_VAR, if other instructions may use the same bytes with a type
 * of the other kind: how the value was extended */
#define IR_IS_UNSIGNED 1
#define IR_IS_SIGNED   2

/* extra of ARG: the callee only reads what the address points to */
#define IR_READ_ONLY 1

/* ═════════════════════════════════════════════════════════════
 * IR Function / Program
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    int  offset;      /* rbp-relative offset (negative) */
    int  size;        /* byte width (1, 2, 4, 8)        */
    bool is_unsigned; /* loads of the parameter zero-extend */
    int  copy_offset, copy_size; /* the parameter is the address of an array or
                       * field, and the function starts with a copy of it to
                       * here; otherwise the size is 0 */
    int  result_of;   /* where the 'update' parameter with this number is
                       * written back, otherwise -1 */
    bool exclusive;   /* no other parameter points to the same variable
                       * (opt_share_params) */
} IRParamInfo;

/* The bytes of one variable, parameter or hidden slot of the frame */
typedef struct {
    int offset;      /* rbp-relative offset (negative) */
    int size;
} IRObject;

typedef struct {
    const char   *name;
    IRInstr      *instrs;
    int           instr_count;
    int           instr_cap;
    int           temp_count;     /* total virtual registers used */
    int           stack_size;     /* aligned frame size (from semantic) */
    int           param_count;    /* total params incl. hidden update-addr args */
    int           visible_param_count; /* original user-visible param count */
    bool          takes_addresses; /* arrays, fields and "update" parameters are
                                    * passed as the address of a variable */
    IRParamInfo  *param_info;     /* array[param_count]: offset/size per param */
    IRObject     *objects;        /* sorted by offset, without overlaps */
    int           object_count;
    int           object_cap;
} IRFunc;

typedef struct {
    IRFunc     *funcs;
    int         func_count;
    int         func_cap;

    IRFunc      top_level;      /* IR for top-level statements */

    const char **strings;       /* string literal table */
    int          str_count;
    int          str_cap;
    int         *str_slots;     /* hash table: 2 * str_cap indices, -1 is free */

    Arena       *arena;
} IRProgram;

/* ═════════════════════════════════════════════════════════════
 * IR–generation API
 * ═════════════════════════════════════════════════════════════ */

void      ir_program_init(IRProgram *p, Arena *arena);

/* Give fn new instructions: a copy of code, in the arena */
void      ir_set_code(IRFunc *fn, const IRInstr *code, int count, Arena *arena);
void      ir_generate(IRProgram *p, ASTProgram *ast);

/* Debug: dump IR to FILE* in text form */
void      ir_dump(const IRProgram *p, FILE *out);

/* Objects of the stack frame (irmem.c).  All accesses that start from an
 * address inside of an object stay in it. */
void            ir_add_object(IRFunc *fn, int offset, int size);
/* The object that contains the byte at offset, or NULL if none is known.
 * Then nothing can be said about where an address that starts there ends. */
const IRObject *ir_object_at(const IRFunc *fn, int offset);
/* Add the objects of another function whose frame is placed 'shift' bytes
 * further down in this one */
void            ir_append_objects(IRFunc *to, const IRFunc *from, int shift);
/* Remove the objects that are not used any more and place the others close
 * together.  Parameters that are not used are at offset 0 then. */
void            ir_shrink_frame(IRFunc *fn);

/* The functions of a program by name (irmem.c) */
typedef struct {
    int *slots;                 /* hash table of functions, -1: empty */
    int  cap;                   /* a power of 2 */
} FuncNames;
uint32_t ir_hash_text(const char *s);
void ir_name_funcs(FuncNames *names, const IRProgram *ir);
void ir_free_names(FuncNames *names);
/* The number of the function in the program, or -1 */
int  ir_find_func(const FuncNames *names, const IRProgram *ir, const char *name);

/* Does the instruction read its dest operand (as an address or as the value
 * to keep) instead of only writing it? */
static inline bool ir_reads_dest(IROpcode op)
{
    return op == IR_INDEX_STORE || op == IR_FIELD_STORE || op == IR_MEMCPY ||
           op == IR_STORE_IND || op == IR_CMOV;
}

/* Can the instruction change variables, elements or members? */
static inline bool ir_writes_memory(IROpcode op)
{
    return op == IR_STORE_VAR || op == IR_INDEX_STORE || op == IR_FIELD_STORE ||
           op == IR_STORE_IND || op == IR_MEMCPY || op == IR_CALL ||
           op == IR_SYSCALL;
}

/* Does the instruction give temp t a new value? */
static inline bool ir_defines(const IRInstr *ins, int t)
{
    return ins->dest.kind == OPER_TEMP && ins->dest.temp_id == t &&
           (!ir_reads_dest(ins->op) || ins->op == IR_CMOV);
}

/* Does the instruction read temp t? */
static inline bool ir_uses(const IRInstr *ins, int t)
{
    return (ins->src1.kind == OPER_TEMP && ins->src1.temp_id == t) ||
           (ins->src2.kind == OPER_TEMP && ins->src2.temp_id == t) ||
           (ins->dest.kind == OPER_TEMP && ins->dest.temp_id == t &&
            ir_reads_dest(ins->op));
}

/* Does the instruction run other code, which may change R10 and R11? */
static inline bool ir_is_call(IROpcode op)
{
    return op == IR_CALL || op == IR_WRITE || op == IR_READ ||
           op == IR_MEMCPY || op == IR_SYSCALL ||
           op == IR_STR_CONCAT || op == IR_STR_EQ;
}

/* Could the instruction stop the program?  Such a division must neither be
 * removed nor run where the source would not have run it. */
static inline bool ir_can_trap(const IRInstr *ins)
{
    return (ins->op == IR_DIV || ins->op == IR_MOD) &&
           !(ins->src2.kind == OPER_IMM && ins->src2.imm != 0);
}

/* Does the next instruction start a new basic block? */
static inline bool ir_ends_block(IROpcode op)
{
    return op == IR_JMP || op == IR_JZ || op == IR_JNZ || op == IR_RET ||
           op == IR_RET_VOID;
}

static inline bool ir_is_cmp(IROpcode op)
{
    return op >= IR_CMP_EQ && op <= IR_CMP_GE;
}

/* The comparison that is true when cmp is false */
static inline IROpcode ir_cmp_opposite(IROpcode cmp)
{
    switch (cmp) {
    case IR_CMP_EQ: return IR_CMP_NE;
    case IR_CMP_NE: return IR_CMP_EQ;
    case IR_CMP_LT: return IR_CMP_GE;
    case IR_CMP_LE: return IR_CMP_GT;
    case IR_CMP_GT: return IR_CMP_LE;
    default:        return IR_CMP_LT;
    }
}

/* The same comparison with its operands exchanged: a < b is b > a */
static inline IROpcode ir_cmp_mirrored(IROpcode cmp)
{
    switch (cmp) {
    case IR_CMP_LT: return IR_CMP_GT;
    case IR_CMP_LE: return IR_CMP_GE;
    case IR_CMP_GT: return IR_CMP_LT;
    case IR_CMP_GE: return IR_CMP_LE;
    default:        return cmp;
    }
}

/* Constant evaluation (irfold.c) — matches the generated code exactly */

/* Canonical immediate for a value of the given type (see irfold.c) */
int64_t   ir_canon(int64_t v, int size, bool is_unsigned);
/* The number that a canonical immediate stands for, as a 64-bit value */
int64_t   ir_extend(int64_t v, int size, bool is_unsigned);
/* Both return false when the operation has no constant result */
bool      ir_fold_binary(IROpcode op, int64_t a, int64_t b, int size,
                         bool is_unsigned, int64_t *out);
bool      ir_fold_unary(IROpcode op, int64_t v, int from_size, int size,
                        int64_t *out);
/* Evaluate ins for the operand values a and b (b is ignored by unary ops) */
bool      ir_fold_instr(const IRInstr *ins, int64_t a, int64_t b, int64_t *out);

#endif /* AXIS_IR_H */
