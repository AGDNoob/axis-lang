/*
 * axis_ssa.h – SSA-based Intermediate Representation for the AXIS compiler.
 *
 * Transforms flat three-address-code IR into SSA form with basic blocks,
 * a control-flow graph, dominator tree, phi functions, and use-def chains.
 *
 * Architecture:
 *   Tier 1 – SSA Construction  (CFG, Dominators, Phi Insertion, Renaming)
 *   Tier 2 – Scalar Opts       (SCCP, Copy Prop, GVN, Phi Elim, ADCE)
 *   Tier 3 – Loop Opts         (LICM)
 *   Tier 4 – Lowering          (Instruction Scheduling)
 *   Tier 5 – Flat-IR passes    (axis_opt.h)
 *   Tier 6 – Final             (Peephole, Branch Relaxation, Scheduling)
 *
 * The SSA pass operates between IR generation and x64 code generation:
 *   AST → IRGen → [SSA Construction → SSA Opts → SSA Destruction] → x64
 */
#ifndef AXIS_SSA_H
#define AXIS_SSA_H

#include "axis_ir.h"
#include "axis_arena.h"

/* ═════════════════════════════════════════════════════════════
 * Optimization Level
 * ═════════════════════════════════════════════════════════════ */

typedef enum {
    OPT_O0,    /* No SSA, only opt_clean_jumps                    */
    OPT_O1,    /* SSA, inlining and flat-IR passes                */
    OPT_O2,    /* Same as O1 with more inlining                   */
    OPT_O3,    /* Same as O1 with even more inlining              */
    OPT_Os,    /* Same as O1, inlining only what saves code       */
} OptLevel;

/* ═════════════════════════════════════════════════════════════
 * Phi Function
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    int   dest;              /* SSA destination temp                 */
    int   original;          /* original (pre-SSA) temp id           */
    int  *args;              /* one SSA temp per predecessor         */
    int  *arg_blocks;        /* predecessor block id for each arg    */
    int   arg_count;
    int   arg_cap;
    bool  eliminated;        /* marked dead by phi-elim              */
} SSAPhi;

/* ═════════════════════════════════════════════════════════════
 * Basic Block
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    int        id;

    /* Instructions: indices into the parent function's instrs array */
    int        instr_start;      /* first instruction index          */
    int        instr_end;        /* one past last instruction index  */

    /* CFG edges */
    int       *preds;
    int        pred_count;
    int        pred_cap;
    int       *succs;
    int        succ_count;
    int        succ_cap;

    /* Dominator tree */
    int        idom;             /* immediate dominator (-1 = entry) */
    int       *dom_frontier;     /* dominance frontier set           */
    int        df_count;
    int        df_cap;
    int        dom_first;        /* numbers of the blocks below it   */
    int        dom_last;         /* (see ssa_dominates)              */
    int       *dom_children;     /* children in the dominator tree   */
    int        dom_child_count;
    int        dom_child_cap;

    /* Phi functions */
    SSAPhi    *phis;
    int        phi_count;
    int        phi_cap;

    bool       is_loop_header;
} SSABlock;

/* ═════════════════════════════════════════════════════════════
 * SSA Function
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    IRFunc     *ir_func;         /* original IR function             */

    /* Basic blocks */
    SSABlock   *blocks;
    int         block_count;
    int         block_cap;

    /* SSA versioning */
    int         ssa_temp_count;  /* total SSA temps allocated        */
    int         orig_temp_count; /* original temp count before SSA   */

    /* Use-def chains */
    int        *def_block;       /* SSA temp → defining block id     */

    Arena      *arena;
} SSAFunc;

/* ═════════════════════════════════════════════════════════════
 * SCCP Lattice value (for Sparse Conditional Constant Propagation)
 * ═════════════════════════════════════════════════════════════ */

typedef enum {
    LATTICE_TOP,         /* unknown / unreached                    */
    LATTICE_CONST,       /* known constant                         */
    LATTICE_BOTTOM,      /* varying / overdefined                  */
} LatticeKind;

typedef struct {
    LatticeKind kind;
    int64_t     value;   /* valid when kind == LATTICE_CONST       */
} LatticeVal;

/* ═════════════════════════════════════════════════════════════
 * GVN Value table entry
 * ═════════════════════════════════════════════════════════════ */

/* Two instructions compute the same value if all of this is equal */
typedef struct {
    IROpcode   op;
    int        extra;            /* extra field from instruction       */
    int        dest_size;
    int        src_size;         /* the width comparisons work on      */
    IROperKind kind[2];          /* operands: a constant ...           */
    int64_t    val[2];           /* ... or the value number of a temp  */
} GVNKey;

typedef struct {
    GVNKey     key;
    int        result_temp;      /* temp that holds this value         */
} GVNEntry;

/* ═════════════════════════════════════════════════════════════
 * SSA Construction API
 * ═════════════════════════════════════════════════════════════ */

/* Build SSA form for a single IR function.
 * Returns a new SSAFunc with basic blocks, CFG, dominator tree,
 * phi functions, and all temps renamed to SSA versions. */
void ssa_construct(SSAFunc *sf, IRFunc *fn, Arena *arena);

/* Does every way to block b lead through block a? */
bool ssa_dominates(const SSAFunc *sf, int a, int b);

/* Add a phi to block b whose dest and arguments are not set yet.  temp: the
 * variable that it stands for. */
SSAPhi *ssa_add_phi(SSAFunc *sf, int b, int temp);

/* ssa_destruct puts the copies for a jump into a block of their own.  If the code
 * gets SSA form again and nothing is left of them, this makes one jump of it. */
void ssa_remove_edge_blocks(SSAFunc *sf);

/* Destroy SSA form: deconstruct phis into copies, flatten back
 * to linear IR.  After this call, fn->instrs is updated. */
void ssa_destruct(SSAFunc *sf);

/* Free SSAFunc internal arrays (not the arena-allocated parts). */
void ssa_func_free(SSAFunc *sf);

/* mem_analyze (see axis_opt.h) for a function in SSA form */
struct MemInfo *ssa_mem_analyze(const SSAFunc *sf);

/* ═════════════════════════════════════════════════════════════
 * What is known about the temps (ssa_range.c)
 * ═════════════════════════════════════════════════════════════ */

/* How each temp is set.  A pass that changes instructions while it uses this
 * may keep the old definitions: they still describe the same values. */
typedef struct {
    const SSAFunc *sf;
    IRInstr       *def;          /* temp → instruction, IR_NOP if none */
    const SSAPhi **phi;          /* temp → phi, NULL if none           */
    int            temp_cap;     /* temps the arrays have room for     */
    bool          *compared;     /* temp → is there a comparison of it? */
    IRInstr       *branch;       /* block → its last instruction       */
    int           *condition;    /* block → the closest one above it (or itself)
                                  * that is only reached under a condition, or 0 */

    /* State of a running query */
    int            steps;
    int            assumed[4];   /* phis for which a range is assumed  */
    int64_t        most[4];      /* ... from 0 to this                 */
    int            assumed_count;
} SSADefs;

void ssa_defs_init(SSADefs *d, const SSAFunc *sf);
void ssa_defs_free(SSADefs *d);
void ssa_defs_set(SSADefs *d, int temp, const IRInstr *ins);

/* All values that an operand can have.  Operands of up to 4 bytes count as
 * 32-bit numbers with a sign, 8-byte operands as 64-bit numbers with a sign,
 * also for unsigned types (this is how immediates are kept). */
typedef struct { int64_t lo, hi; } SSARange;

/* The values that op can have where block runs */
SSARange ssa_range(SSADefs *d, const IROper *op, int block);

/* Is op always a multiple of c where block runs?  (c is not 0) */
bool ssa_is_multiple(SSADefs *d, const IROper *op, int64_t c, bool is_unsigned,
                     int block);

/* ═════════════════════════════════════════════════════════════
 * Tier 2 – Scalar Optimizations (SSA form)
 * ═════════════════════════════════════════════════════════════ */

/* Sparse Conditional Constant Propagation */
void ssa_sccp(SSAFunc *sf);

/* SSA Copy Propagation – eliminate redundant temp-to-temp copies */
void ssa_copyprop(SSAFunc *sf);

/* Aggressive Dead Code Elimination – removes all non-essential instrs */
void ssa_adce(SSAFunc *sf);

/* Simplify arithmetic, and replace divisions by constants (ssa_arith.c) */
void ssa_arith(SSAFunc *sf);

/* Replace multiplications by constants with shifts and additions.  Other
 * passes understand a multiplication better, so this comes late. */
void ssa_expand_mul(SSAFunc *sf);

/* Global Value Numbering – eliminate redundant computations */
void ssa_gvn(SSAFunc *sf);

/* Use a value that is in a temp already instead of loading it from memory again
 * (ssa_mem.c).  Returns whether there was one. */
bool ssa_reuse_loads(SSAFunc *sf);

/* Phi Elimination – remove trivial and unnecessary phi functions */
void ssa_phi_elim(SSAFunc *sf);

/* ═════════════════════════════════════════════════════════════
 * Tier 3 – Loop Optimizations (SSA form)
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    int  header;
    int  before;            /* the only block that leads into the loop, or -1 */
    int  parent;            /* the loop around it, or -1 */
    int  depth;             /* 1 for a loop that is in no other one */
    int *blocks;
    int  block_count;
    bool has_inner;         /* another loop is inside */
    bool is_quiet;          /* no calls, input, output or possible errors */
} SSALoop;

typedef struct {
    SSAFunc *sf;
    SSALoop *loops;         /* outer loops come before the ones inside */
    int      count;
    int     *loop_of;       /* block → innermost loop, or -1 */
    int     *order;         /* blocks, each after the one above it in the
                             * dominator tree */
} SSALoops;

void ssa_find_loops(SSALoops *ls, SSAFunc *sf);
void ssa_free_loops(SSALoops *ls);
/* Is the block in loop l, or in one inside of it? */
bool ssa_in_loop(const SSALoops *ls, int block, int l);

/* Calculate what is the same in every iteration before the loop (ssa_loop.c) */
void ssa_licm(SSAFunc *sf);

/* A multiplication of a loop variable becomes a variable of its own that grows
 * with it (ssa_steps.c) */
void ssa_reduce_steps(SSAFunc *sf);

/* ═════════════════════════════════════════════════════════════
 * Tier 4 – Lowering
 * ═════════════════════════════════════════════════════════════ */

/* Calculate results where they are needed, and the next value of a loop
 * variable after the last use of the old one (ssa_place.c) */
void ssa_place(SSAFunc *sf);

/* ═════════════════════════════════════════════════════════════
 * Top-level Pipeline
 * ═════════════════════════════════════════════════════════════ */

/* Put the bodies of functions in the place of their calls, as far as the
 * level allows, and drop the functions that main does not need.  Works on the
 * flat IR (opt_inline.c). */
void opt_inline(IRProgram *ir, OptLevel level);

/* Loops test their condition at the end, and once before the first iteration
 * (opt_loop.c).  Works before SSA construction only. */
void opt_invert_loops(IRFunc *fn, OptLevel level, Arena *arena);

/* Several iterations of small loops at once (opt_unroll.c).  Works on flat IR
 * that was on SSA form before.  ssa_can_unroll tells whether it is worth to
 * leave SSA form for that.  A loop that contained only small ones can be a small
 * one afterwards, so ask again. */
bool ssa_can_unroll(SSAFunc *sf, OptLevel level, bool again);
bool opt_unroll_loops(IRFunc *fn, OptLevel level, bool again, Arena *arena);

/* Run the complete SSA optimization pipeline on an IRProgram.
 * OptLevel decides how much is inlined. */
void ssa_optimize(IRProgram *ir, OptLevel level, Arena *arena, bool verbose);

/* The same for a script, which has to start at once: each function on its own,
 * without inlining, and nothing at all if the script is very long.  Returns the
 * level that this corresponds to. */
OptLevel ssa_optimize_script(IRProgram *ir, Arena *arena, bool verbose);

#endif /* AXIS_SSA_H */
