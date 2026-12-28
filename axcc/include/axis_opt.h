/*
 * axis_opt.h – Flat-IR optimization passes for the AXIS compiler.
 *
 * These complement the SSA-level passes declared in axis_ssa.h.
 * opt_clean_jumps always runs, everything else from -O1 on.
 */
#ifndef AXIS_OPT_H
#define AXIS_OPT_H

#include "axis_ir.h"

/* ═════════════════════════════════════════════════════════════
 * Jumps (opt_jumps.c)
 * ═════════════════════════════════════════════════════════════ */

/* Remove needless jumps and code that is never reached.  keep_loops: jumps to
 * the "jmp top" of a loop stay, so that every loop keeps its own end. */
void opt_clean_jumps(IRFunc *fn, bool keep_loops);

/* ═════════════════════════════════════════════════════════════
 * Values without jumps (opt_select.c)
 * ═════════════════════════════════════════════════════════════ */

/* If the two ways after a condition only set one or two temps, calculate both
 * values and choose with IR_CMOV. */
void opt_if_convert(IRFunc *fn);

/* ═════════════════════════════════════════════════════════════
 * What nothing needs (opt_elim.c)
 * ═════════════════════════════════════════════════════════════ */

/* Remove calculations whose result nothing reads */
void opt_remove_unused(IRFunc *fn);

/* Remove stores and copies to parts of the frame that nothing reads, or that
 * are overwritten before anything reads them.  Returns whether there were some. */
bool opt_dead_store(IRFunc *fn);

/* ═════════════════════════════════════════════════════════════
 * Arrays and fields as parameters (opt_params.c)
 * ═════════════════════════════════════════════════════════════ */

/* Functions use the variable of the caller instead of a copy, if nobody can see
 * a difference.  Runs before everything else, on the whole program. */
void opt_share_params(IRProgram *ir);

/* ═════════════════════════════════════════════════════════════
 * Tail calls (opt_tailcall.c)
 * ═════════════════════════════════════════════════════════════ */

/* A call of the function itself whose result is returned at once becomes a jump
 * to the start.  Runs before SSA construction: the parameters get new values. */
void opt_tail_call(IRFunc *fn, Arena *arena);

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

/* Calls visit for every part of the frame that ins could read */
typedef void (*MemVisitor)(void *data, int start, int end);
void mem_visit_reads(const MemInfo *m, const IRInstr *ins, MemVisitor visit, void *data);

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

/* Could ins write one of the bytes that the access touches? */
bool mem_writes(const MemInfo *m, const IRInstr *ins, const MemAccess *a,
                bool same_values);

/* Must the load or store 'access' keep its place relative to 'other', any
 * instruction of the function?  True if one writes what the other touches. */
bool mem_conflict(const MemInfo *m, const IRInstr *access, const IRInstr *other,
                  bool same_values);

/* Shared helpers (used across opt_*.c files) */
int *opt_count_uses(const IRFunc *fn);   /* reads per temp; the caller frees it */
int *opt_count_defs(const IRFunc *fn);   /* writes per temp; the caller frees it */

/* Keep variables, members and elements in temps instead of the stack if all
 * accesses to them have a known place (opt_slots.c).  Has to run before SSA
 * construction, which gives each value its own temp. */
void opt_frame_to_temps(IRFunc *fn, Arena *arena);

int  func_max_label(const IRFunc *fn);

#endif /* AXIS_OPT_H */
