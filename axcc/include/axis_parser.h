/*
 * axis_parser.h – AXIS recursive-descent parser interface.
 *
 * Consumes an array of Token and produces an ASTProgram (arena-allocated).
 */
#ifndef AXIS_PARSER_H
#define AXIS_PARSER_H

#include "axis_ast.h"
#include "axis_arena.h"
#include "axis_token.h"

#include <setjmp.h>

/* Error message for "geometry.axis.length2", needs "geometry", ".", "length2" */
#define ENDING_IN_CODE "write '%s%s%s' here, '.axis' only belongs in the " \
                       "import line"

typedef struct {
    Token      *tokens;
    int         token_count;
    int         pos;
    Token      *cur;            /* points to tokens[pos] */
    Arena      *arena;
    const SourceFile *file;     /* for error messages */
    bool        is_imported;    /* the mode of this file does not matter */
    bool        seen_code;      /* something else than imports was parsed */
    ASTImport **imports;        /* all that were parsed so far */
    int         import_count;
    int         nesting;        /* parentheses etc. that are open now */
    int         else_whens;     /* the same for 'else when' */

    /* Check mode: collect errors and recover instead of aborting */
    bool        check_mode;
    int         error_count;
    jmp_buf    *err_jmp;        /* recovery point (only used when check_mode) */
} Parser;

void        parser_init(Parser *p, Token *tokens, int token_count,
                         Arena *arena, const SourceFile *file);
ASTProgram *parser_parse(Parser *p);

#endif /* AXIS_PARSER_H */
