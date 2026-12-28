/*
 * axis_semantic.h – AXIS semantic analyser interface.
 *
 * Multi-pass analysis:
 *   Pass 0a: Collect field definitions
 *   Pass 0b: Collect enum definitions
 *   Pass 1 : Collect function signatures
 *   Pass 2 : Analyse function bodies (type-check, annotate AST)
 *   Pass 3 : Analyse top-level statements (script mode)
 *
 * Annotates AST nodes with inferred types and stack layout information.
 */
#ifndef AXIS_SEMANTIC_H
#define AXIS_SEMANTIC_H

#include "axis_ast.h"
#include "axis_arena.h"
#include "axis_types.h"

#include <setjmp.h>

/* ── Symbol ─────────────────────────────────────────────────── */

typedef struct Symbol Symbol;
struct Symbol {
    const char   *name;
    const char   *type_name;      /* "i32", "bool", "array", field/enum name */
    bool          is_mutable;
    int           stack_offset;
    bool          is_param;
    bool          is_update;      /* parameter "update" modifier */
    ASTTypeNode  *array_type;     /* non-NULL for array variables  */
    bool          used;           /* set when variable is referenced */
    int          *input_flag_offset; /* AST slot holding the input flag's stack offset, 0 = no input() yet */
    SrcLoc        def_loc;        /* location of definition */
    SrcLoc        cast_loc;       /* 'update name as type' that gave it its type */
    bool          loop_type;      /* a loop has given it a larger type */
    bool          has_error;      /* its declaration was wrong, this is already reported */
    Symbol       *next;           /* linked list within scope      */
};

typedef struct FuncSig FuncSig;
struct FuncSig {
    const char   *name;
    ASTParam     *params;
    int           param_count;
    const char   *return_type;    /* NULL → void */
    FuncSig      *next;
};

/* ── Scope ──────────────────────────────────────────────────── */

typedef struct Scope Scope;
struct Scope {
    Scope  *parent;
    Symbol *symbols;              /* singly-linked list */
};

/* ── Type changes ───────────────────────────────────────────── */

/* Type and place of a variable at some point of the program */
typedef struct {
    Symbol       *sym;
    const char   *type;
    int           offset;
    SrcLoc        loc;            /* of the cast */
} VarState;

/* ── Analyser ───────────────────────────────────────────────── */

typedef struct {
    Arena       *arena;
    const SourceFile *file;      /* file of the current definition (for diagnostics) */

    Scope       *global_scope;
    Scope       *current_scope;

    /* Registered type definitions */
    TypeEnv      types;

    /* Function signature table */
    FuncSig     *func_sigs;       /* linked list */

    /* Current function being analysed (NULL at top level) */
    ASTFunction *current_func;
    int          stack_offset;    /* grows positive, stored as negative */
    int          loop_depth;      /* for break/continue validation     */

    /* Loop flag stack (for flagged break/continue) */
    #define MAX_FLAG_DEPTH 16
    const char  *flag_stack[MAX_FLAG_DEPTH];
    int          flag_count;

    /* What variables were before 'update name as type', oldest first */
    VarState    *casts;
    int          cast_count, cast_cap;

    /* Check mode: collect errors instead of aborting */
    bool         check_mode;
    int          error_count;
    jmp_buf      err_jmp;         /* recovery point */
    bool         check_unused;    /* report unused variables */
    bool         check_dead;      /* report dead code ranges */
    bool         in_vardecl_init; /* true while analysing vardecl RHS */
} Semantic;

/* ── Public API ─────────────────────────────────────────────── */

void semantic_init(Semantic *s, Arena *arena);

/* Returns 0 on success, non-zero on first error (printed to stderr). */
int  semantic_analyze(Semantic *s, ASTProgram *prog);

#endif /* AXIS_SEMANTIC_H */
