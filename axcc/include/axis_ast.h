/*
 * axis_ast.h – Abstract Syntax Tree node definitions for AXIS.
 *
 * All AST nodes are arena-allocated.  Lists use (pointer, count) pairs.
 * Expression / statement nodes are tagged unions keyed by ExprKind / StmtKind.
 */
#ifndef AXIS_AST_H
#define AXIS_AST_H

#include "axis_common.h"
#include "axis_token.h"

/* ── Forward declarations ─────────────────────────────────── */
typedef struct ASTExpr       ASTExpr;
typedef struct ASTStmt       ASTStmt;
typedef struct ASTTypeNode   ASTTypeNode;
typedef struct ASTMatchArm   ASTMatchArm;
typedef struct ASTFieldMember ASTFieldMember;

/* ── Source file ──────────────────────────────────────────── */

typedef struct {
    const char *path;           /* as shown in messages */
    const char *text;
    const char *prefix;         /* in front of all names of this file:
                                 * "geometry" for "geometry.Vec2", NULL if
                                 * the program has only one file */
} SourceFile;

/* ═════════════════════════════════════════════════════════════
 * Type Nodes
 * ═════════════════════════════════════════════════════════════ */

typedef enum {
    TYPE_NODE_SIMPLE,       /* i32, bool, str, or named type */
    TYPE_NODE_ARRAY,        /* (element_type; size)           */
} TypeNodeKind;

struct ASTTypeNode {
    TypeNodeKind kind;
    SrcLoc       loc;
    union {
        /* file: the imported file in front of the name (geometry.Vec2) */
        struct { const char *name; const char *file; } simple;
        struct { ASTTypeNode *elem; int size; }     array;
    };
};

/* ═════════════════════════════════════════════════════════════
 * Expression Nodes
 * ═════════════════════════════════════════════════════════════ */

typedef enum {
    EXPR_INT_LIT,           /* 42, 0xFF, 0b1010             */
    EXPR_STRING_LIT,        /* "hello"                      */
    EXPR_BOOL_LIT,          /* true / false                 */
    EXPR_IDENT,             /* variable or function name    */
    EXPR_BINARY,            /* left op right                */
    EXPR_UNARY,             /* op operand                   */
    EXPR_CALL,              /* name(args...)                */
    EXPR_INDEX,             /* array[index]                 */
    EXPR_FIELD_ACCESS,      /* obj.member                   */
    EXPR_ENUM_ACCESS,       /* Enum::Variant                */
    EXPR_ARRAY_LIT,         /* [1, 2, 3]                    */
    EXPR_COPY,              /* copy expr                    */
    EXPR_COPY_CAST,         /* copy expr as type            */
    EXPR_RANGE,             /* start..end  (or with step)   */
    EXPR_INPUT,             /* input(prompt?)               */
    EXPR_INPUT_FAILED,      /* var_input_failed()           */
} ExprKind;

struct ASTExpr {
    ExprKind    kind;
    SrcLoc      loc;
    const char *inferred_type;  /* filled by semantic pass (e.g. "i32") */
    ASTTypeNode *type_node;     /* full type when inferred_type is "array" */
    int         depth;          /* levels of expressions below this one */
    union {
        /* EXPR_INT_LIT */
        struct { int64_t value; }                               int_lit;

        /* EXPR_STRING_LIT */
        struct { const char *value; }                           string_lit;

        /* EXPR_BOOL_LIT */
        struct { bool value; }                                  bool_lit;

        /* EXPR_IDENT */
        struct { const char *name; }                            ident;

        /* EXPR_BINARY – op stored as TokenType (TOK_PLUS, etc.) */
        struct { ASTExpr *left; TokenType op; ASTExpr *right; } binary;

        /* EXPR_UNARY – op is TOK_MINUS, TOK_NOT, TOK_BANG */
        struct { TokenType op; ASTExpr *operand; }              unary;

        /* EXPR_CALL */
        struct {
            const char *name;
            const char *file;           /* imported file or NULL */
            ASTExpr   **args;
            bool       *update_flags;   /* per-arg "update" flag */
            int         arg_count;
        } call;

        /* EXPR_INDEX */
        struct { ASTExpr *array; ASTExpr *index; }              index;

        /* EXPR_FIELD_ACCESS */
        struct { ASTExpr *object; const char *member; }         field_access;

        /* EXPR_ENUM_ACCESS */
        struct {
            const char *enum_name;
            const char *variant;
            const char *file;           /* imported file or NULL */
        } enum_access;

        /* EXPR_ARRAY_LIT */
        struct { ASTExpr **elements; int count; }               array_lit;

        /* EXPR_COPY  (compile_time: false = runtime, true = compile) */
        struct { ASTExpr *expr; bool compile_time; }            copy;

        /* EXPR_COPY_CAST  (copy value + cast to target type) */
        struct {
            ASTExpr     *expr;
            ASTTypeNode *target_type;
            int          old_size, new_size;
            bool         is_signed_src;
        } copy_cast;

        /* EXPR_RANGE  (step may be NULL) */
        struct { ASTExpr *start; ASTExpr *end; ASTExpr *step; } range;

        /* EXPR_INPUT  (prompt may be NULL) */
        struct { ASTExpr *prompt; }                             input;

        /* EXPR_INPUT_FAILED  (var_name = prefix before "_input_failed") */
        struct { const char *var_name; int input_flag_offset; } input_failed;
    };
};

/* ═════════════════════════════════════════════════════════════
 * Statement Nodes
 * ═════════════════════════════════════════════════════════════ */

typedef enum {
    STMT_VAR_DECL,          /* name: type = value           */
    STMT_ASSIGN,            /* name = value                 */
    STMT_INDEX_ASSIGN,      /* array[idx] = value           */
    STMT_FIELD_ASSIGN,      /* obj.member = value           */
    STMT_COMPOUND_ASSIGN,   /* target op= value             */
    STMT_EXPR,              /* expression as statement      */
    STMT_WRITE,             /* write / writeln              */
    STMT_IF,                /* when ... else ...            */
    STMT_WHILE,             /* while condition: body        */
    STMT_REPEAT,            /* repeat: body (infinite loop) */
    STMT_FOR,               /* for var in iter: body        */
    STMT_BREAK,             /* break / stop                 */
    STMT_CONTINUE,          /* continue / skip              */
    STMT_RETURN,            /* return value                 */
    STMT_MATCH,             /* match expr: arms...          */
    STMT_SYSCALL,           /* syscall(args...)             */
    STMT_UPDATE_CAST,       /* update name as type          */
} StmtKind;

/* Match arm (used inside STMT_MATCH) */
struct ASTMatchArm {
    ASTExpr  *pattern;      /* NULL → wildcard (_)  */
    ASTStmt **body;
    int       body_count;
    bool      is_wildcard;
    SrcLoc    loc;
};

/* A variable whose type 'update name as type' changes in a branch or loop:
 * what it is below the branch, or in all rounds of the loop */
typedef struct CastJoin CastJoin;
struct CastJoin {
    const char *name;
    const char *type;
    int         offset;         /* its stack slot */
    CastJoin   *next;
};

struct ASTStmt {
    StmtKind kind;
    SrcLoc   loc;
    CastJoin *joins;            /* filled by semantic pass */
    union {
        /* STMT_VAR_DECL */
        struct {
            const char  *name;
            ASTTypeNode *type_node;     /* NULL if inferred          */
            ASTExpr     *value;         /* NULL if no initializer    */
            int          stack_offset;  /* filled by semantic pass   */
            int          total_size;    /* filled by semantic pass   */
            int          input_flag_offset; /* stack offset for input flag (0 if not input) */
            bool         is_const;      /* true if declared with const */
            bool         is_alias;      /* alias: shares the source's slot */
        } var_decl;

        /* STMT_ASSIGN */
        struct {
            const char *name;
            ASTExpr    *value;
            int         input_flag_offset; /* set for name = input() */
        } assign;

        /* STMT_INDEX_ASSIGN */
        struct {
            ASTExpr *array;
            ASTExpr *index;
            ASTExpr *value;
        } index_assign;

        /* STMT_FIELD_ASSIGN */
        struct {
            ASTExpr    *object;
            const char *member;
            ASTExpr    *value;
        } field_assign;

        /* STMT_COMPOUND_ASSIGN – op is TOK_PLUS_ASSIGN etc. */
        struct {
            ASTExpr  *target;
            TokenType op;
            ASTExpr  *value;
        } compound_assign;

        /* STMT_EXPR */
        struct {
            ASTExpr *expr;
        } expr_stmt;

        /* STMT_WRITE */
        struct {
            ASTExpr *value;
            bool     newline;       /* true = writeln, false = write */
        } write;

        /* STMT_IF */
        struct {
            ASTExpr  *condition;
            ASTStmt **body;
            int       body_count;
            ASTStmt **else_body;    /* NULL if no else clause */
            int       else_count;
        } if_stmt;

        /* STMT_WHILE */
        struct {
            ASTExpr    *condition;
            ASTStmt   **body;
            int         body_count;
            const char *flag;       /* optional @flag name (NULL if none) */
        } while_loop;

        /* STMT_REPEAT */
        struct {
            ASTStmt   **body;
            int         body_count;
            const char *flag;       /* optional @flag name (NULL if none) */
        } repeat_loop;

        /* STMT_FOR */
        struct {
            const char *var_name;
            ASTExpr    *iterable;   /* RangeExpr or array */
            ASTStmt   **body;
            int         body_count;
            /* Populated by semantic pass for array iteration */
            ASTTypeNode *elem_type;       /* NULL when iterating a range */
            int         array_count;      /* number of elements     */
            const char *var_type;
            int         var_offset;       /* stack slot of the loop variable */
            const char *flag;       /* optional @flag name (NULL if none) */
        } for_loop;

        /* STMT_RETURN */
        struct {
            ASTExpr *value;         /* NULL for bare return */
        } return_stmt;

        /* STMT_MATCH */
        struct {
            ASTExpr     *expr;
            ASTMatchArm *arms;      /* arena-allocated array */
            int          arm_count;
        } match;

        /* STMT_SYSCALL */
        struct {
            ASTExpr **args;
            int       arg_count;
        } syscall;

        /* STMT_BREAK */
        struct {
            const char *flag;   /* NULL = innermost loop */
        } break_stmt;

        /* STMT_CONTINUE */
        struct {
            const char *flag;   /* NULL = innermost loop */
        } continue_stmt;

        /* STMT_UPDATE_CAST */
        struct {
            const char  *var_name;
            ASTTypeNode *target_type;
            int          new_offset;    /* filled by semantic pass */
        } update_cast;
    };
};

/* ═════════════════════════════════════════════════════════════
 * Definition Nodes (top-level constructs)
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    const char  *name;
    ASTTypeNode *type_node;
    bool         is_update;     /* "update" modifier on parameter */
    bool         is_copy;       /* "copy" modifier on parameter   */
    int          stack_offset;  /* filled by semantic pass */
    int          wb_offset;     /* caller-address slot of an update param */
    int          input_flag_offset; /* set when the param receives input() */
    SrcLoc       loc;
} ASTParam;

typedef struct {
    const char   *name;
    ASTParam     *params;       /* arena-allocated array */
    int           param_count;
    ASTTypeNode  *return_type;  /* NULL → void */
    ASTStmt     **body;
    int           body_count;
    int           stack_size;   /* filled by semantic pass */
    bool          is_exported;
    SrcLoc        loc;
    const SourceFile *file;     /* where loc and all locations below are */
} ASTFunction;

struct ASTFieldMember {
    const char      *name;
    ASTTypeNode     *type_node;
    ASTExpr         *default_value;     /* NULL if none */
    ASTFieldMember  *inline_members;    /* for nested inline fields */
    int              inline_count;
    bool             is_const;
    SrcLoc           loc;
};

typedef struct {
    const char     *name;
    ASTFieldMember *members;    /* arena-allocated array */
    int             member_count;
    bool            is_const;   /* no member can be changed */
    bool            is_exported;
    SrcLoc          loc;
    const SourceFile *file;
} ASTFieldDef;

typedef struct {
    const char *name;
    uint64_t    value;
    bool        has_value;      /* false → auto-assigned */
    SrcLoc      loc;
} ASTEnumVariant;

typedef struct {
    const char     *name;
    const char     *underlying_type;  /* e.g. "i32" (default) */
    ASTEnumVariant *variants;         /* arena-allocated array */
    int             variant_count;
    bool            is_exported;
    SrcLoc          loc;
    const SourceFile *file;
} ASTEnumDef;

/* ═════════════════════════════════════════════════════════════
 * Imports
 * ═════════════════════════════════════════════════════════════ */

/* One name in "import a, b as c from file.axis" */
typedef struct {
    const char *name;           /* as defined in the other file */
    const char *local;          /* as used here (after "as")    */
    SrcLoc      loc;
} ASTImportName;

typedef struct {
    const char    *path;        /* without ".axis": "shapes/circle" */
    const char    *local;       /* "circle" or the name after "as", NULL if
                                 * single names are imported     */
    ASTImportName *names;       /* arena-allocated array         */
    int            name_count;
    SrcLoc         loc;         /* of the path                   */
    bool           is_broken;   /* has characters that the lexer does not
                                 * know, only in check mode      */
} ASTImport;

/* ═════════════════════════════════════════════════════════════
 * Program (root node)
 * ═════════════════════════════════════════════════════════════ */

typedef enum {
    MODE_SCRIPT,
    MODE_COMPILE,
} ProgramMode;

typedef struct {
    ProgramMode    mode;
    ASTImport     *imports;     /* arena-allocated array */
    int            import_count;
    ASTFunction   *functions;   /* arena-allocated array */
    int            func_count;
    ASTStmt      **statements;  /* top-level statements */
    int            stmt_count;
    int            top_stack_size;  /* frame of the top-level code (semantic) */
    ASTFieldDef   *field_defs;  /* arena-allocated array */
    int            field_count;
    ASTEnumDef    *enum_defs;   /* arena-allocated array */
    int            enum_count;
    SrcLoc         loc;
    SrcLoc         end_loc;     /* end of the file */
    const SourceFile *file;     /* the file with the top-level statements */
} ASTProgram;

/* ═════════════════════════════════════════════════════════════
 * AST Dump (pretty-print to file)
 * ═════════════════════════════════════════════════════════════ */

void ast_dump(const ASTProgram *prog, FILE *out);

#endif /* AXIS_AST_H */
