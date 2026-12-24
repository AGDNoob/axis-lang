/*
 * axis_opt.h – Flat-IR optimization passes for the AXIS compiler.
 *
 * These complement the SSA-level passes declared in axis_ssa.h.
 * opt_dce always runs, everything else from -O1 on.
 */
#ifndef AXIS_OPT_H
#define AXIS_OPT_H

#include "axis_ir.h"

/* ═════════════════════════════════════════════════════════════
 * Dead Code Elimination
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_dce – Remove unreachable instructions from every function.
 *
 * Instructions following an unconditional IR_JMP, IR_RET, or
 * IR_RET_VOID are eliminated until the next IR_LABEL is reached
 * (since a label may be a jump target from elsewhere).
 */
void opt_dce(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Constant Folding & Propagation
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_constfold – Fold compile-time constant arithmetic and propagate
 * known values through temporaries.
 *
 * Repeatedly scans each function:
 *  - Binary ops (ADD, SUB, MUL, …) on two immediates → IR_LOAD_IMM
 *  - Unary ops (NEG, LOG_NOT) on an immediate       → IR_LOAD_IMM
 *  - Comparisons on two immediates                   → IR_LOAD_IMM 0/1
 *  - Conditional jumps (JZ/JNZ) on immediates        → NOP or IR_JMP
 *  - Temps assigned a single constant are propagated to their uses
 */
void opt_constfold(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Strength Reduction
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_strength_reduce – Replace expensive operations with cheaper ones.
 *
 *   • MUL by power-of-2  → SHL
 *   • unsigned DIV by power-of-2 → SHR (logical)
 *   • unsigned MOD by power-of-2 → AND with (n-1)
 */
void opt_strength_reduce(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Load-Store Elimination
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_loadstore_elim – Eliminate redundant LOAD_VAR instructions.
 *
 * Tracks which stack slots are cached in temps after STORE_VAR.
 * When a LOAD_VAR loads a slot that is already cached, it is
 * replaced with IR_MOV from the cached temp.
 */
void opt_loadstore_elim(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Peephole Optimizations
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_peephole – IR-level algebraic simplifications.
 *
 * Eliminates identity operations (x+0, x*1, x-x, self-MOV, etc.)
 * and replaces them with cheaper MOV or LOAD_IMM instructions.
 */
void opt_peephole(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Copy Propagation
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_copyprop – Eliminate redundant temp-to-temp copies.
 *
 * For each temp with a single definition that is a MOV from another
 * single-definition temp, replace all uses with the source temp.
 */
void opt_copyprop(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Loop Inversion
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_loop_invert – Convert top-test loops to bottom-test form.
 *
 * Transforms: LABEL top → [cond] → JZ/JNZ exit → [body] → JMP top
 * Into:       [guard_cond] → JZ/JNZ exit → LABEL top → [body] → [cond] → inv_branch top
 *
 * Eliminates the unconditional JMP from the hot loop path.
 */
void opt_loop_invert(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Redundant Instruction Elimination
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_rie – Remove instructions whose dest temp is overwritten
 * before it is ever read.
 *
 * For each IR instruction that writes to a temp, scan forward to find
 * either a use (read) of that temp, a label/branch (basic-block boundary),
 * or another write to the same temp.  If another write is found first,
 * the original instruction is dead and can be eliminated.
 */
void opt_rie(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Dead Store Elimination
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_dead_store – Remove stores and copies to parts of the frame that
 * nothing reads, or that are overwritten before anything reads them.
 */
void opt_dead_store(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Tail Call Optimization
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_tail_call – Convert self-recursive tail calls into jumps.
 *
 * Detects pattern: IR_ARG... IR_CALL self IR_RET (returning call
 * result) and replaces with parameter stores + JMP to entry label.
 */
void opt_tail_call(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Jump Threading
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_jump_thread – Thread jumps through intermediate blocks.
 *
 * When a JMP/JZ/JNZ targets a label followed only by another JMP,
 * redirect to the final target. Follows chains up to 8 hops.
 */
void opt_jump_thread(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * If-Conversion (CMOV)
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_if_convert – Replace simple if/else diamonds with CMOV.
 *
 * Pattern: CMP → JZ/JNZ → MOV/LOAD_IMM → JMP → LABEL → MOV/LOAD_IMM → LABEL
 * Converted to: CMP → MOV default → CMOV alternate, cond
 */
void opt_if_convert(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * CFG Simplification
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_simplify_cfg – Simplify the control-flow graph.
 *
 * Removes redundant JMP-to-next-label, merges consecutive labels,
 * and eliminates empty basic blocks.
 */
void opt_simplify_cfg(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Reassociation
 * ═════════════════════════════════════════════════════════════ */

/*
 * opt_reassociate – Reassociate chains of associative/commutative ops.
 *
 * Combines: op t1, t0, imm1; op t2, t1, imm2 (t1 single-use)
 * Into:     op t2, t0, (imm1 ⊕ imm2)
 * For ADD, MUL, AND, OR, XOR.
 */
void opt_reassociate(IRProgram *ir);

/* ── New GCC -O1 equivalent passes ────────────────────────── */
void opt_fwdprop(IRProgram *ir);
void opt_sink(IRProgram *ir);
void opt_vrp(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Memory accesses (opt_alias.c)
 * ═════════════════════════════════════════════════════════════ */

/* The place that a load or store works on: base + index * scale + disp */
typedef struct {
    IROper base;        /* stack slot (its start) or pointer in a temp */
    IROper index;       /* OPER_NONE if there is none, never a constant */
    int    scale;
    int    disp;
    int    size;        /* bytes */
    bool   is_store;
} MemAccess;

/* Describe LOAD_VAR, STORE_VAR, FIELD_*, INDEX_* and STORE_IND.  Returns false
 * for all other instructions. */
bool mem_access(const IRInstr *ins, MemAccess *a);

/* What is known about the addresses in a function.  Stays right while
 * instructions are removed, moved, or replaced by accesses to the same place;
 * new temps must not be used as addresses.  (On SSA form: ssa_mem_analyze.) */
typedef struct MemInfo MemInfo;
MemInfo *mem_analyze(const IRFunc *fn);
void     mem_free(MemInfo *m);

/* Could ins, an instruction of the analyzed function, write or read one of the
 * bytes [start, end) of the frame?  Offsets are relative to rbp. */
bool mem_may_write(const MemInfo *m, const IRInstr *ins, int start, int end);
bool mem_may_read(const MemInfo *m, const IRInstr *ins, int start, int end);

/* The part of the frame outside of which the store or copy ins writes nothing.
 * Returns false if ins is a call, or could write anywhere. */
bool mem_store_range(const MemInfo *m, const IRInstr *ins, int *start, int *end);
/* The same for stores that surely write all bytes of the range */
bool mem_exact_store(const IRInstr *ins, int *start, int *end);

/* Do two accesses possibly touch the same byte?  same_values: a temp that both
 * use has the same value in both, so no new value was assigned in between
 * (false for accesses in different iterations of a loop). */
bool mem_accesses_overlap(const MemInfo *m, const MemAccess *a, const MemAccess *b,
                          bool same_values);

/* Must the load or store 'access' keep its place relative to 'other', any
 * instruction of the function?  True if one writes what the other touches. */
bool mem_conflict(const MemInfo *m, const IRInstr *access, const IRInstr *other,
                  bool same_values);

/* Shared helpers (used across opt_*.c files) */
bool is_pure_op(IROpcode op);
int *opt_count_uses(const IRFunc *fn);   /* reads per temp; the caller frees it */
int *opt_count_defs(const IRFunc *fn);   /* writes per temp; the caller frees it */

/* Keep variables whose address is never used in temps instead of the stack.
 * Has to run before SSA construction, which gives each value its own temp. */
void opt_vars_to_temps(IRFunc *fn);

bool has_complex_params(const IRFunc *fn);
int  func_max_label(const IRFunc *fn);

#endif /* AXIS_OPT_H */
