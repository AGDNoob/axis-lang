/*
 * parser.c – Recursive-descent parser for the AXIS language.
 *
 * Operator precedence (lowest → highest):
 *   1. or        (logical)
 *   2. and       (logical)
 *   3. |         (bitwise OR)
 *   4. ^         (bitwise XOR)
 *   5. &         (bitwise AND)
 *   6. == !=     (equality)
 *   7. < <= > >= (relational)
 *   8. << >>     (shift)
 *   9. + -       (additive)
 *  10. * / %     (multiplicative)
 *  11. - ! not   (unary)
 *  12. [] .      (postfix: index, field access)
 */

#include "axis_parser.h"
#include "axis_error.h"
#include "axis_files.h"
#include <stdarg.h>
#include <setjmp.h>
#include <limits.h>
#include <ctype.h>

/* ═════════════════════════════════════════════════════════════
 * Helpers
 * ═════════════════════════════════════════════════════════════ */

static void parse_error(Parser *p, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int line = p->cur ? p->cur->loc.line : 0;
    int col  = p->cur ? p->cur->loc.col  : 0;
    diag_reportv(DIAG_ERROR, p->file->path, p->file->text, line, col, fmt, ap);
    va_end(ap);
    p->error_count++;
    if (p->error_count >= 20) {
        diag_simple(DIAG_ERROR, "too many errors, aborting");
        exit(1);
    }
    if (p->check_mode) {
        longjmp(*p->err_jmp, 1);
    }
    exit(1);
}

static inline Token *cur(Parser *p)
{
    return p->cur;
}

static inline bool at_end(Parser *p)
{
    return !p->cur || p->cur->type == TOK_EOF;
}

static inline bool match(Parser *p, TokenType t)
{
    return p->cur && p->cur->type == t;
}

static inline bool match2(Parser *p, TokenType a, TokenType b)
{
    return p->cur && (p->cur->type == a || p->cur->type == b);
}

static inline bool match3(Parser *p, TokenType a, TokenType b, TokenType c)
{
    return p->cur && (p->cur->type == a || p->cur->type == b || p->cur->type == c);
}

static void advance(Parser *p)
{
    p->pos++;
    p->cur = (p->pos < p->token_count) ? &p->tokens[p->pos] : NULL;
}

static Token *expect(Parser *p, TokenType t)
{
    if (!match(p, t)) {
        parse_error(p, "expected %s, got %s",
                    token_type_name(t),
                    p->cur ? token_type_name(p->cur->type) : "EOF");
    }
    Token *tok = p->cur;
    advance(p);
    return tok;
}

static Token *peek(Parser *p, int offset)
{
    int idx = p->pos + offset;
    return (idx >= 0 && idx < p->token_count) ? &p->tokens[idx] : NULL;
}

/* "alias" is only a keyword in front of another name, so variables that
 * are called alias keep working. */
static bool at_alias(Parser *p)
{
    Token *next = peek(p, 1);
    return match(p, TOK_IDENT) && strcmp(cur(p)->str_val, "alias") == 0
        && next && next->type == TOK_IDENT;
}

/* "import", "export" and "from" are no keywords either.  A name that is
 * followed by another word cannot be the start of any other statement. */
static bool is_word(const Token *t)
{
    if (!t || t->type == TOK_AND || t->type == TOK_OR || t->type == TOK_AS ||
        t->type == TOK_IN || t->length == 0)
        return false;
    return t->type == TOK_IDENT ||
           (t->type != TOK_STRING_LIT && t->start[0] >= 'a' && t->start[0] <= 'z');
}

static bool at_name(Parser *p, int offset, const char *name)
{
    Token *t = peek(p, offset);
    return t && t->type == TOK_IDENT && strcmp(t->str_val, name) == 0;
}

/* The current token in quotes for "expected ..., got ..." */
static const char *cur_text(Parser *p)
{
    Token *t = cur(p);
    if (!t || t->length == 0 || t->type == TOK_NEWLINE) return "end of line";
    char *text = arena_alloc(p->arena, (size_t)t->length + 3);
    snprintf(text, (size_t)t->length + 3, "'%.*s'", t->length, t->start);
    return text;
}

static bool at_import(Parser *p)
{
    Token *next = peek(p, 1);
    if (!at_name(p, 0, "import") || !next) return false;
    if (next->type == TOK_DOT) {
        if (peek(p, 2)->type != TOK_IDENT) return true;
        /* A member of a variable called import, or import .shapes.circle */
        const Token *t = next;
        while (t->type == TOK_DOT || t->type == TOK_IDENT ||
               t->type == TOK_SLASH || t->type == TOK_AS) t++;
        return next->start > cur(p)->start + cur(p)->length &&
               (t->type == TOK_NEWLINE || t->type == TOK_EOF);
    }
    if (next->type == TOK_STAR)
        return at_name(p, 2, "from") || peek(p, 2)->type == TOK_AS;
    if (next->type == TOK_LBRACE) return true;
    /* A variable called import cannot exist before the first line of code */
    if (next->type == TOK_NEWLINE || next->type == TOK_EOF ||
        next->type == TOK_LBRACKET)
        return !p->seen_code;
    if (next->type == TOK_LPAREN) {     /* import (a, b) from file.axis */
        int i = 2;
        while (peek(p, i) && peek(p, i)->type != TOK_RPAREN &&
               peek(p, i)->type != TOK_NEWLINE)
            i++;
        return at_name(p, i + 1, "from") &&
               (is_word(peek(p, i + 2)) || peek(p, i + 2)->type == TOK_DOTDOT);
    }
    return is_word(next) || next->type == TOK_DOTDOT ||
           next->type == TOK_SLASH || next->type == TOK_STRING_LIT ||
           next->type == TOK_INT_LIT;
}

static bool at_export(Parser *p)
{
    return at_name(p, 0, "export") && is_word(peek(p, 1));
}

/* geometry.axis.length2(): the current token is the first dot.  This is only
 * called if ".axis" cannot be something that the file exports. */
static void reject_ending(Parser *p, const char *file)
{
    if (!at_name(p, 1, "axis") || peek(p, 2)->type != TOK_DOT ||
        peek(p, 3)->type != TOK_IDENT)
        return;
    const char *name  = peek(p, 3)->str_val;
    const char *right = NULL;               /* name of the file in the code */
    for (int i = 0; i < p->import_count; i++) {
        const ASTImport *imp  = p->imports[i];
        const char      *last = strrchr(imp->path, '/');
        last = last ? last + 1 : imp->path;
        if (imp->local && strcmp(imp->local, file) == 0) {
            right = file;
            break;
        }
        if (strcmp(last, file) != 0) continue;
        right = imp->local ? imp->local : file;
        for (int n = 0; n < imp->name_count; n++) {
            if (strcmp(imp->names[n].name, name) != 0) continue;
            advance(p);
            parse_error(p, ENDING_IN_CODE, "", "", imp->names[n].local);
        }
    }
    if (!right) return;
    advance(p);
    parse_error(p, ENDING_IN_CODE, right, ".", name);
}

/* The parser and the passes after it are recursive.  With these limits, 6 MB of
 * stack are enough (Linux has 8, for Windows see the Makefile). */
#define MAX_NESTING 1000        /* (((x))) or f(f(f(x))) */
#define MAX_DEPTH   5000        /* x + x + x, or 'else when' in a row */

/* e is made of part, and maybe of others */
static void add_part(Parser *p, ASTExpr *e, const ASTExpr *part)
{
    e->depth = AXIS_MAX(e->depth, part->depth + 1);
    if (e->depth > MAX_DEPTH)
        parse_error(p, "the expression is too long, split it into several "
                       "parts (the limit is %d operators in a row)", MAX_DEPTH);
}

static void skip_newlines(Parser *p)
{
    while (match(p, TOK_NEWLINE))
        advance(p);
}

static SrcLoc loc(Parser *p)
{
    if (p->cur) return p->cur->loc;
    SrcLoc s = {0, 0};
    return s;
}

/* Arena helpers for node allocation */
#define NEW_EXPR(p)   ((ASTExpr *)arena_alloc((p)->arena, sizeof(ASTExpr)))
#define NEW_STMT(p)   ((ASTStmt *)arena_alloc((p)->arena, sizeof(ASTStmt)))

/* Dynamic list helpers – grow an arena-allocated pointer array.
 * We keep a small local buffer, then copy into the arena at the end. */
typedef struct { void **items; int count; int cap; } PtrVec;

static void ptrvec_init(PtrVec *v)
{
    v->items = NULL;
    v->count = 0;
    v->cap   = 0;
}

static void ptrvec_push(PtrVec *v, void *item, Arena *a)
{
    if (v->count == v->cap) {
        int newcap = v->cap ? v->cap * 2 : 8;
        void **buf = (void **)arena_alloc(a, (size_t)newcap * sizeof(void *));
        if (v->items)
            memcpy(buf, v->items, (size_t)v->count * sizeof(void *));
        v->items = buf;
        v->cap   = newcap;
    }
    v->items[v->count++] = item;
}

/* ═════════════════════════════════════════════════════════════
 * Forward declarations
 * ═════════════════════════════════════════════════════════════ */

static ASTExpr     *parse_expression(Parser *p);
static ASTStmt     *parse_statement(Parser *p);
static ASTTypeNode *parse_type_node(Parser *p);
static void         parse_block(Parser *p, ASTStmt ***out_body, int *out_count);

/* ═════════════════════════════════════════════════════════════
 * Type parsing
 * ═════════════════════════════════════════════════════════════ */

static bool is_type_token(TokenType t)
{
    return t == TOK_I8  || t == TOK_I16 || t == TOK_I32 || t == TOK_I64 ||
           t == TOK_U8  || t == TOK_U16 || t == TOK_U32 || t == TOK_U64 ||
           t == TOK_BOOL || t == TOK_STR;
}

static const char *type_token_str(TokenType t)
{
    switch (t) {
    case TOK_I8:   return "i8";   case TOK_I16:  return "i16";
    case TOK_I32:  return "i32";  case TOK_I64:  return "i64";
    case TOK_U8:   return "u8";   case TOK_U16:  return "u16";
    case TOK_U32:  return "u32";  case TOK_U64:  return "u64";
    case TOK_BOOL: return "bool"; case TOK_STR:  return "str";
    default:       return NULL;
    }
}

static ASTTypeNode *parse_array_type(Parser *p)
{
    TokenType open = cur(p)->type;
    TokenType close = (open == TOK_LPAREN) ? TOK_RPAREN : TOK_RBRACKET;
    advance(p);

    if (++p->nesting > MAX_NESTING)
        parse_error(p, "too many arrays in each other (the limit is %d)", MAX_NESTING);
    ASTTypeNode *elem = parse_type_node(p);
    p->nesting--;
    int size = 0;
    if (match(p, TOK_SEMICOLON)) {
        advance(p);
        if (!match(p, TOK_INT_LIT))
            parse_error(p, "expected array size");
        uint64_t count = (uint64_t)cur(p)->int_val;
        if (count == 0)
            parse_error(p, "array size must be positive");
        size = (int)AXIS_MIN(count, INT_MAX);   /* too large anyway */
        advance(p);
    }
    expect(p, close);

    ASTTypeNode *n = ARENA_NEW(p->arena, ASTTypeNode);
    n->kind       = TYPE_NODE_ARRAY;
    n->array.elem = elem;
    n->array.size = size;
    return n;
}

static ASTTypeNode *parse_type_node(Parser *p)
{
    /* Array: (elem; size) or [elem; size] */
    if (match2(p, TOK_LPAREN, TOK_LBRACKET))
        return parse_array_type(p);

    /* Scalar or named type */
    if (p->cur && is_type_token(p->cur->type)) {
        ASTTypeNode *n = ARENA_NEW(p->arena, ASTTypeNode);
        n->kind        = TYPE_NODE_SIMPLE;
        n->loc         = loc(p);
        n->simple.name = type_token_str(p->cur->type);
        advance(p);
        return n;
    }
    if (match(p, TOK_IDENT)) {
        ASTTypeNode *n = ARENA_NEW(p->arena, ASTTypeNode);
        n->kind        = TYPE_NODE_SIMPLE;
        n->loc         = loc(p);
        n->simple.name = cur(p)->str_val;
        advance(p);
        if (match(p, TOK_DOT)) {        /* file.Type */
            reject_ending(p, n->simple.name);
            advance(p);
            n->simple.file = n->simple.name;
            n->simple.name = expect(p, TOK_IDENT)->str_val;
        }
        return n;
    }
    parse_error(p, "expected type, got %s",
                p->cur ? token_type_name(p->cur->type) : "EOF");
    return NULL; /* unreachable */
}

/* ═════════════════════════════════════════════════════════════
 * Expression parsing (precedence climbing)
 * ═════════════════════════════════════════════════════════════ */

static ASTExpr *parse_unary(Parser *p);

/* Rest of name(args...) or file.name(args...), starting at the '(' */
static ASTExpr *parse_call(Parser *p, const char *file, const char *name,
                           SrcLoc l)
{
    expect(p, TOK_LPAREN);
    PtrVec args;
    ptrvec_init(&args);
    if (!match(p, TOK_RPAREN)) {
        ptrvec_push(&args, parse_expression(p), p->arena);
        while (match(p, TOK_COMMA)) {
            advance(p);
            ptrvec_push(&args, parse_expression(p), p->arena);
        }
    }
    expect(p, TOK_RPAREN);
    ASTExpr *e = NEW_EXPR(p);
    e->kind = EXPR_CALL;
    e->loc  = l;
    e->call.name      = name;
    e->call.file      = file;
    e->call.args      = (ASTExpr **)args.items;
    e->call.arg_count = args.count;
    for (int i = 0; i < args.count; i++) add_part(p, e, e->call.args[i]);
    if (args.count > 0)
        e->call.update_flags = arena_alloc(p->arena,
                                           (size_t)args.count * sizeof(bool));
    return e;
}

/* Rest of Enum::Variant or file.Enum::Variant, starting at the '::' */
static ASTExpr *parse_enum_access(Parser *p, const char *file,
                                  const char *name, SrcLoc l)
{
    expect(p, TOK_COLONCOLON);
    if (!match(p, TOK_IDENT))
        parse_error(p, "expected variant name after '::'");
    ASTExpr *e = NEW_EXPR(p);
    e->kind = EXPR_ENUM_ACCESS;
    e->loc  = l;
    e->enum_access.enum_name = name;
    e->enum_access.file      = file;
    e->enum_access.variant   = cur(p)->str_val;
    advance(p);
    return e;
}

/* ---- primary ---- */
static ASTExpr *parse_primary(Parser *p)
{
    /* Integer literal */
    if (match(p, TOK_INT_LIT)) {
        ASTExpr *e = NEW_EXPR(p);
        e->kind = EXPR_INT_LIT;
        e->loc  = loc(p);
        e->int_lit.value = cur(p)->int_val;
        advance(p);
        return e;
    }

    /* String literal */
    if (match(p, TOK_STRING_LIT)) {
        ASTExpr *e = NEW_EXPR(p);
        e->kind = EXPR_STRING_LIT;
        e->loc  = loc(p);
        e->string_lit.value = cur(p)->str_val;
        advance(p);
        return e;
    }

    /* Boolean literals */
    if (match(p, TOK_TRUE)) {
        ASTExpr *e = NEW_EXPR(p);
        e->kind = EXPR_BOOL_LIT;
        e->loc  = loc(p);
        e->bool_lit.value = true;
        advance(p);
        return e;
    }
    if (match(p, TOK_FALSE)) {
        ASTExpr *e = NEW_EXPR(p);
        e->kind = EXPR_BOOL_LIT;
        e->loc  = loc(p);
        e->bool_lit.value = false;
        advance(p);
        return e;
    }

    /* copy [.mode] expr [as type] */
    if (match(p, TOK_COPY)) {
        SrcLoc l = loc(p);
        advance(p);
        bool compile_time = false;
        if (match(p, TOK_DOT)) {
            advance(p);
            if (match(p, TOK_IDENT) && strcmp(cur(p)->str_val, "runtime") == 0) {
                advance(p);
            } else if (match(p, TOK_COMPILE)) {
                compile_time = true;
                advance(p);
            } else {
                parse_error(p, "expected 'runtime' or 'compile' after 'copy.'");
            }
        }
        ASTExpr *operand = parse_unary(p);  /* copy applies to a single operand */

        /* copy expr as TYPE → copy cast */
        if (match(p, TOK_AS)) {
            advance(p);
            ASTTypeNode *target = parse_type_node(p);
            ASTExpr *e = NEW_EXPR(p);
            e->kind = EXPR_COPY_CAST;
            e->loc  = l;
            e->copy_cast.expr        = operand;
            e->copy_cast.target_type = target;
            add_part(p, e, operand);
            return e;
        }

        ASTExpr *e = NEW_EXPR(p);
        e->kind = EXPR_COPY;
        e->loc  = l;
        e->copy.expr         = operand;
        e->copy.compile_time = compile_time;
        add_part(p, e, operand);
        return e;
    }

    /* Array literal [...] */
    if (match(p, TOK_LBRACKET)) {
        SrcLoc l = loc(p);
        advance(p);
        PtrVec elems;
        ptrvec_init(&elems);
        if (!match(p, TOK_RBRACKET)) {
            ptrvec_push(&elems, parse_expression(p), p->arena);
            while (match(p, TOK_COMMA)) {
                advance(p);
                ptrvec_push(&elems, parse_expression(p), p->arena);
            }
        }
        expect(p, TOK_RBRACKET);
        ASTExpr *e = NEW_EXPR(p);
        e->kind = EXPR_ARRAY_LIT;
        e->loc  = l;
        e->array_lit.elements = (ASTExpr **)elems.items;
        e->array_lit.count    = elems.count;
        for (int i = 0; i < elems.count; i++)
            add_part(p, e, e->array_lit.elements[i]);
        return e;
    }

    /* Built-in input(): input() or input(prompt) */
    if (match(p, TOK_INPUT)) {
        SrcLoc l = loc(p);
        advance(p);
        expect(p, TOK_LPAREN);
        ASTExpr *prompt = NULL;
        if (!match(p, TOK_RPAREN))
            prompt = parse_expression(p);
        expect(p, TOK_RPAREN);
        ASTExpr *e = NEW_EXPR(p);
        e->kind = EXPR_INPUT;
        e->loc  = l;
        e->input.prompt = prompt;
        if (prompt) add_part(p, e, prompt);
        return e;
    }

    /* Identifier, function call, enum access, or _input_failed() */
    if (match(p, TOK_IDENT)) {
        if (at_alias(p))
            parse_error(p, "'alias' can only be used to declare a variable: "
                           "name: type = alias other");
        SrcLoc l = loc(p);
        const char *name = cur(p)->str_val;
        advance(p);

        /* Check for var_input_failed() pattern */
        {
            size_t nlen = strlen(name);
            const char *suffix = "_input_failed";
            size_t slen = strlen(suffix);
            if (nlen > slen && strcmp(name + nlen - slen, suffix) == 0
                && match(p, TOK_LPAREN)) {
                advance(p);
                expect(p, TOK_RPAREN);
                /* extract variable name prefix */
                size_t plen = nlen - slen;
                char *var = arena_alloc(p->arena, plen + 1);
                memcpy(var, name, plen);
                var[plen] = '\0';
                ASTExpr *e = NEW_EXPR(p);
                e->kind = EXPR_INPUT_FAILED;
                e->loc  = l;
                e->input_failed.var_name = var;
                return e;
            }
        }

        /* Enum access: Name::Variant */
        if (match(p, TOK_COLONCOLON))
            return parse_enum_access(p, NULL, name, l);

        /* Function call: name(args...) */
        if (match(p, TOK_LPAREN))
            return parse_call(p, NULL, name, l);

        /* Plain identifier */
        ASTExpr *e = NEW_EXPR(p);
        e->kind = EXPR_IDENT;
        e->loc  = l;
        e->ident.name = name;
        return e;
    }

    /* Parenthesised expression */
    if (match(p, TOK_LPAREN)) {
        advance(p);
        ASTExpr *e = parse_expression(p);
        expect(p, TOK_RPAREN);
        return e;
    }

    parse_error(p, "unexpected token in expression: %s",
                p->cur ? token_type_name(p->cur->type) : "EOF");
    return NULL; /* unreachable */
}

/* ---- postfix: [index], .member ---- */
static ASTExpr *parse_postfix(Parser *p)
{
    ASTExpr *e = parse_primary(p);
    while (match2(p, TOK_LBRACKET, TOK_DOT)) {
        if (match(p, TOK_LBRACKET)) {
            advance(p);
            ASTExpr *idx = parse_expression(p);
            expect(p, TOK_RBRACKET);
            ASTExpr *n = NEW_EXPR(p);
            n->kind = EXPR_INDEX;
            n->loc  = e->loc;
            n->index.array = e;
            n->index.index = idx;
            add_part(p, n, e);
            add_part(p, n, idx);
            e = n;
        } else { /* TOK_DOT */
            Token *t = peek(p, 4);      /* file.axis.name( or :: */
            if (e->kind == EXPR_IDENT && t &&
                (t->type == TOK_LPAREN || t->type == TOK_COLONCOLON))
                reject_ending(p, e->ident.name);
            advance(p);
            if (!match(p, TOK_IDENT))
                parse_error(p, "expected member name after '.'");
            const char *member = cur(p)->str_val;
            advance(p);
            if (e->kind == EXPR_IDENT) {    /* e is an imported file */
                if (match(p, TOK_LPAREN)) {
                    e = parse_call(p, e->ident.name, member, e->loc);
                    continue;
                }
                if (match(p, TOK_COLONCOLON)) {
                    e = parse_enum_access(p, e->ident.name, member, e->loc);
                    continue;
                }
            }
            ASTExpr *n = NEW_EXPR(p);
            n->kind = EXPR_FIELD_ACCESS;
            n->loc  = e->loc;
            n->field_access.object = e;
            n->field_access.member = member;
            add_part(p, n, e);
            e = n;
        }
    }
    return e;
}

/* ---- unary ---- */
static ASTExpr *parse_unary(Parser *p)
{
    if (++p->nesting > MAX_NESTING)
        parse_error(p, "the expression is nested too deeply, split it into "
                       "several parts (the limit is %d)", MAX_NESTING);
    ASTExpr *e;
    if (match(p, TOK_MINUS) || match2(p, TOK_BANG, TOK_NOT)) {
        e = NEW_EXPR(p);
        e->kind = EXPR_UNARY;
        e->loc  = loc(p);
        e->unary.op = cur(p)->type;
        advance(p);
        e->unary.operand = parse_unary(p);
        add_part(p, e, e->unary.operand);
    } else {
        e = parse_postfix(p);
    }
    p->nesting--;
    return e;
}

/* ---- binary precedence levels ---- */

/* Helper macro for left-associative binary levels */
#define DEFINE_BINARY_LEVEL(name, next, ...)                              \
static ASTExpr *name(Parser *p)                                           \
{                                                                         \
    ASTExpr *e = next(p);                                                 \
    TokenType _ops[] = { __VA_ARGS__ };                                   \
    for (;;) {                                                            \
        bool found = false;                                               \
        for (int _i = 0; _i < (int)AXIS_ARRAY_LEN(_ops); _i++) {         \
            if (match(p, _ops[_i])) {                                     \
                SrcLoc l = loc(p);                                        \
                TokenType op = cur(p)->type;                              \
                advance(p);                                               \
                ASTExpr *right = next(p);                                 \
                ASTExpr *n = NEW_EXPR(p);                                 \
                n->kind         = EXPR_BINARY;                            \
                n->loc          = l;                                      \
                n->binary.left  = e;                                      \
                n->binary.op    = op;                                     \
                n->binary.right = right;                                  \
                add_part(p, n, e);                                        \
                add_part(p, n, right);                                    \
                e = n;                                                    \
                found = true;                                             \
                break;                                                    \
            }                                                             \
        }                                                                 \
        if (!found) break;                                                \
    }                                                                     \
    return e;                                                             \
}

/* 10. multiplicative: * / % */
DEFINE_BINARY_LEVEL(parse_multiplicative, parse_unary, TOK_STAR, TOK_SLASH, TOK_PERCENT)

/* 9. additive: + - */
DEFINE_BINARY_LEVEL(parse_additive, parse_multiplicative, TOK_PLUS, TOK_MINUS)

/* 8. shift: << >> */
DEFINE_BINARY_LEVEL(parse_shift, parse_additive, TOK_LSHIFT, TOK_RSHIFT)

/* 7. relational: < <= > >= */
DEFINE_BINARY_LEVEL(parse_comparison, parse_shift, TOK_LT, TOK_LE, TOK_GT, TOK_GE)

/* 6. equality: == != */
DEFINE_BINARY_LEVEL(parse_equality, parse_comparison, TOK_EQ, TOK_NE)

/* 5. bitwise AND: & */
DEFINE_BINARY_LEVEL(parse_bitwise_and, parse_equality, TOK_AMP)

/* 4. bitwise XOR: ^ */
DEFINE_BINARY_LEVEL(parse_bitwise_xor, parse_bitwise_and, TOK_CARET)

/* 3. bitwise OR: | */
DEFINE_BINARY_LEVEL(parse_bitwise_or, parse_bitwise_xor, TOK_PIPE)

/* 2. logical AND */
DEFINE_BINARY_LEVEL(parse_logical_and, parse_bitwise_or, TOK_AND)

/* 1. logical OR */
DEFINE_BINARY_LEVEL(parse_logical_or, parse_logical_and, TOK_OR)

static ASTExpr *parse_expression(Parser *p)
{
    return parse_logical_or(p);
}

/* ═════════════════════════════════════════════════════════════
 * Block parsing
 * ═════════════════════════════════════════════════════════════ */

/* Check mode only: go on after a mistake.  start is where the statement or
 * definition with the mistake begins.  The code in the block below it is still
 * checked, so that all mistakes are found, and the lines after it do not get
 * wrong messages. */
static void skip_broken(Parser *p, int start)
{
    int open = 0;       /* blocks that were not finished */
    for (int i = start; i < p->pos; i++) {
        if (p->tokens[i].type == TOK_INDENT) open++;
        if (p->tokens[i].type == TOK_DEDENT) open--;
    }
    const Token *first = &p->tokens[start], *kind = peek(p, start + 2 - p->pos);
    bool has_code = first->type != TOK_MATCH &&
                    !(kind && (kind->type == TOK_FIELD || kind->type == TOK_ENUM));

    do {
        while (open == 0 && !at_end(p) && !match(p, TOK_NEWLINE) &&
               !match2(p, TOK_INDENT, TOK_DEDENT))
            advance(p);
        skip_newlines(p);
        if (open == 0 && has_code && match(p, TOK_INDENT)) {
            ASTStmt **body;
            int       count;
            parse_block(p, &body, &count);
        } else if (open > 0 || match(p, TOK_INDENT)) {
            do {
                if (match(p, TOK_INDENT)) open++;
                if (match(p, TOK_DEDENT)) open--;
                advance(p);
            } while (open > 0 && !at_end(p));
            open = 0;
        }
    } while (match(p, TOK_ELSE));
}

/* A statement in a block, or NULL if it has a mistake (only in check mode) */
static ASTStmt *parse_checked(Parser *p)
{
    if (!p->check_mode) return parse_statement(p);

    jmp_buf  here, *outer = p->err_jmp;
    const int start = p->pos;
    const int nesting = p->nesting, else_whens = p->else_whens;
    ASTStmt *volatile stmt = NULL;
    p->err_jmp = &here;
    if (setjmp(here) == 0) {
        stmt = parse_statement(p);
        p->err_jmp = outer;
    } else {
        p->err_jmp = outer;
        p->nesting    = nesting;
        p->else_whens = else_whens;
        skip_broken(p, start);
    }
    return stmt;
}

static void parse_block(Parser *p, ASTStmt ***out_body, int *out_count)
{
    expect(p, TOK_INDENT);
    PtrVec stmts;
    ptrvec_init(&stmts);
    while (!match(p, TOK_DEDENT)) {
        if (at_end(p))
            parse_error(p, "unexpected EOF in block");
        if (match(p, TOK_NEWLINE)) {
            advance(p);
            continue;
        }
        ASTStmt *stmt = parse_checked(p);
        if (stmt) ptrvec_push(&stmts, stmt, p->arena);
    }
    expect(p, TOK_DEDENT);
    *out_body  = (ASTStmt **)stmts.items;
    *out_count = stmts.count;
}

/* ═════════════════════════════════════════════════════════════
 * Statement parsing
 * ═════════════════════════════════════════════════════════════ */

static ASTStmt *parse_var_decl(Parser *p, bool is_const)
{
    SrcLoc l = loc(p);
    const char *name = expect(p, TOK_IDENT)->str_val;
    expect(p, TOK_COLON);
    ASTTypeNode *type = parse_type_node(p);
    ASTExpr *value = NULL;
    bool is_alias = false;
    if (match(p, TOK_ASSIGN)) {
        advance(p);
        if (at_alias(p)) {
            is_alias = true;
            advance(p);
        }
        value = parse_expression(p);
    }
    skip_newlines(p);

    ASTStmt *s = NEW_STMT(p);
    s->kind = STMT_VAR_DECL;
    s->loc  = l;
    s->var_decl.name         = name;
    s->var_decl.type_node    = type;
    s->var_decl.value        = value;
    s->var_decl.stack_offset = 0;
    s->var_decl.total_size   = 0;
    s->var_decl.input_flag_offset = 0;
    s->var_decl.is_const     = is_const;
    s->var_decl.is_alias     = is_alias;
    return s;
}

static ASTStmt *parse_return(Parser *p)
{
    SrcLoc l = loc(p);
    advance(p); /* RETURN */
    ASTExpr *value = NULL;
    if (!match3(p, TOK_NEWLINE, TOK_DEDENT, TOK_EOF))
        value = parse_expression(p);
    skip_newlines(p);

    ASTStmt *s = NEW_STMT(p);
    s->kind = STMT_RETURN;
    s->loc  = l;
    s->return_stmt.value = value;
    return s;
}

static ASTStmt *parse_if(Parser *p)
{
    SrcLoc l = loc(p);
    expect(p, TOK_WHEN);
    ASTExpr *cond = parse_expression(p);
    expect(p, TOK_COLON);
    skip_newlines(p);

    ASTStmt **body;
    int body_count;
    parse_block(p, &body, &body_count);

    ASTStmt **else_body  = NULL;
    int       else_count = 0;
    if (match(p, TOK_ELSE)) {
        advance(p);
        if (match(p, TOK_WHEN)) {
            /* else when → chained if */
            if (++p->else_whens > MAX_DEPTH)
                parse_error(p, "too many 'else when' in a row, use 'match' "
                               "(the limit is %d)", MAX_DEPTH);
            ASTStmt *chained = parse_if(p);
            p->else_whens--;
            else_body  = (ASTStmt **)arena_alloc(p->arena, sizeof(ASTStmt *));
            else_body[0] = chained;
            else_count = 1;
        } else {
            expect(p, TOK_COLON);
            skip_newlines(p);
            parse_block(p, &else_body, &else_count);
        }
    }

    ASTStmt *s = NEW_STMT(p);
    s->kind = STMT_IF;
    s->loc  = l;
    s->if_stmt.condition  = cond;
    s->if_stmt.body       = body;
    s->if_stmt.body_count = body_count;
    s->if_stmt.else_body  = else_body;
    s->if_stmt.else_count = else_count;
    return s;
}

static ASTStmt *parse_while(Parser *p, const char *flag)
{
    SrcLoc l = loc(p);
    expect(p, TOK_WHILE);
    ASTExpr *cond = parse_expression(p);
    expect(p, TOK_COLON);
    skip_newlines(p);

    ASTStmt **body;
    int body_count;
    parse_block(p, &body, &body_count);

    ASTStmt *s = NEW_STMT(p);
    s->kind = STMT_WHILE;
    s->loc  = l;
    s->while_loop.condition  = cond;
    s->while_loop.body       = body;
    s->while_loop.body_count = body_count;
    s->while_loop.flag       = flag;
    return s;
}

static ASTStmt *parse_repeat(Parser *p, const char *flag)
{
    SrcLoc l = loc(p);
    advance(p); /* REPEAT (or LOOP, both map to TOK_REPEAT) */
    expect(p, TOK_COLON);
    skip_newlines(p);

    ASTStmt **body;
    int body_count;
    parse_block(p, &body, &body_count);

    ASTStmt *s = NEW_STMT(p);
    s->kind = STMT_REPEAT;
    s->loc  = l;
    s->repeat_loop.body       = body;
    s->repeat_loop.body_count = body_count;
    s->repeat_loop.flag       = flag;
    return s;
}

static ASTStmt *parse_match(Parser *p)
{
    SrcLoc l = loc(p);
    advance(p); /* MATCH */
    ASTExpr *expr = parse_expression(p);
    expect(p, TOK_COLON);
    skip_newlines(p);

    expect(p, TOK_INDENT);
    PtrVec arms;
    ptrvec_init(&arms);
    while (!match(p, TOK_DEDENT)) {
        if (at_end(p))
            parse_error(p, "unexpected EOF in match statement");
        if (match(p, TOK_NEWLINE)) { advance(p); continue; }

        ASTMatchArm *arm = ARENA_NEW(p->arena, ASTMatchArm);
        arm->loc = loc(p);
        arm->is_wildcard = false;
        arm->pattern     = NULL;

        /* Wildcard: _ */
        if (match(p, TOK_UNDERSCORE)) {
            arm->is_wildcard = true;
            advance(p);
        } else if (match(p, TOK_IDENT) && strcmp(cur(p)->str_val, "_") == 0) {
            arm->is_wildcard = true;
            advance(p);
        } else {
            arm->pattern = parse_expression(p);
        }
        expect(p, TOK_COLON);
        skip_newlines(p);
        parse_block(p, &arm->body, &arm->body_count);
        ptrvec_push(&arms, arm, p->arena);
    }
    expect(p, TOK_DEDENT);

    ASTStmt *s = NEW_STMT(p);
    s->kind = STMT_MATCH;
    s->loc  = l;
    s->match.expr      = expr;
    s->match.arms       = (arms.count > 0) ? (ASTMatchArm *)arena_alloc(p->arena, (size_t)arms.count * sizeof(ASTMatchArm)) : NULL;
    s->match.arm_count  = arms.count;
    /* Copy from pointer array into contiguous array */
    for (int i = 0; i < arms.count; i++)
        s->match.arms[i] = *(ASTMatchArm *)arms.items[i];
    return s;
}

static ASTStmt *parse_for(Parser *p, const char *flag)
{
    SrcLoc l = loc(p);
    expect(p, TOK_FOR);
    const char *var_name = expect(p, TOK_IDENT)->str_val;
    expect(p, TOK_IN);

    ASTExpr *iterable;
    /* range(start, end[, step]) */
    if (match(p, TOK_IDENT) && strcmp(cur(p)->str_val, "range") == 0) {
        SrcLoc rl = loc(p);
        advance(p);
        expect(p, TOK_LPAREN);
        ASTExpr *start = parse_expression(p);
        expect(p, TOK_COMMA);
        ASTExpr *end = parse_expression(p);
        ASTExpr *step = NULL;
        if (match(p, TOK_COMMA)) {
            advance(p);
            step = parse_expression(p);
        }
        expect(p, TOK_RPAREN);
        iterable = NEW_EXPR(p);
        iterable->kind = EXPR_RANGE;
        iterable->loc  = rl;
        iterable->range.start = start;
        iterable->range.end   = end;
        iterable->range.step  = step;
    } else {
        iterable = parse_expression(p);
    }

    expect(p, TOK_COLON);
    skip_newlines(p);

    ASTStmt **body;
    int body_count;
    parse_block(p, &body, &body_count);

    ASTStmt *s = NEW_STMT(p);
    s->kind = STMT_FOR;
    s->loc  = l;
    s->for_loop.var_name   = var_name;
    s->for_loop.iterable   = iterable;
    s->for_loop.body       = body;
    s->for_loop.body_count = body_count;
    s->for_loop.flag       = flag;
    return s;
}

static ASTStmt *parse_write(Parser *p)
{
    SrcLoc l = loc(p);
    bool newline = (cur(p)->type == TOK_WRITELN);
    advance(p);
    expect(p, TOK_LPAREN);
    ASTExpr *value = parse_expression(p);
    expect(p, TOK_RPAREN);
    skip_newlines(p);

    ASTStmt *s = NEW_STMT(p);
    s->kind = STMT_WRITE;
    s->loc  = l;
    s->write.value   = value;
    s->write.newline = newline;
    return s;
}

static ASTStmt *parse_expr_statement(Parser *p)
{
    ASTExpr *expr = parse_expression(p);

    /* Compound assignment operators */
    static const TokenType compound_ops[] = {
        TOK_PLUS_ASSIGN, TOK_MINUS_ASSIGN, TOK_STAR_ASSIGN,
        TOK_SLASH_ASSIGN, TOK_PERCENT_ASSIGN,
        TOK_AMP_ASSIGN, TOK_PIPE_ASSIGN, TOK_CARET_ASSIGN,
        TOK_LSHIFT_ASSIGN, TOK_RSHIFT_ASSIGN,
    };
    for (int i = 0; i < (int)AXIS_ARRAY_LEN(compound_ops); i++) {
        if (match(p, compound_ops[i])) {
            TokenType op = cur(p)->type;
            advance(p);
            ASTExpr *val = parse_expression(p);
            skip_newlines(p);
            ASTStmt *s = NEW_STMT(p);
            s->kind = STMT_COMPOUND_ASSIGN;
            s->loc  = expr->loc;
            s->compound_assign.target = expr;
            s->compound_assign.op     = op;
            s->compound_assign.value  = val;
            return s;
        }
    }

    /* Plain assignment */
    if (match(p, TOK_ASSIGN)) {
        advance(p);
        ASTExpr *val = parse_expression(p);
        skip_newlines(p);

        /* Determine target kind */
        if (expr->kind == EXPR_INDEX) {
            ASTStmt *s = NEW_STMT(p);
            s->kind = STMT_INDEX_ASSIGN;
            s->loc  = expr->loc;
            s->index_assign.array = expr->index.array;
            s->index_assign.index = expr->index.index;
            s->index_assign.value = val;
            return s;
        }
        if (expr->kind == EXPR_FIELD_ACCESS) {
            ASTStmt *s = NEW_STMT(p);
            s->kind = STMT_FIELD_ASSIGN;
            s->loc  = expr->loc;
            s->field_assign.object = expr->field_access.object;
            s->field_assign.member = expr->field_access.member;
            s->field_assign.value  = val;
            return s;
        }
        if (expr->kind == EXPR_IDENT) {
            ASTStmt *s = NEW_STMT(p);
            s->kind = STMT_ASSIGN;
            s->loc  = expr->loc;
            s->assign.name  = expr->ident.name;
            s->assign.value = val;
            return s;
        }
        parse_error(p, "invalid assignment target");
    }

    skip_newlines(p);
    ASTStmt *s = NEW_STMT(p);
    s->kind = STMT_EXPR;
    s->loc  = expr->loc;
    s->expr_stmt.expr = expr;
    return s;
}

static void misplaced_import(Parser *p)
{
    parse_error(p, "'import' has to be at the top of the file, "
                   "before all other code");
}

static ASTStmt *parse_statement(Parser *p)
{
    if (at_import(p)) misplaced_import(p);
    if (at_export(p))
        parse_error(p, "'export' is only allowed at the top level of a file");

    /* update cast: update ident as type */
    if (match(p, TOK_UPDATE)) {
        Token *nxt = peek(p, 1);
        if (nxt && nxt->type == TOK_IDENT) {
            Token *nxt2 = peek(p, 2);
            if (nxt2 && nxt2->type == TOK_AS) {
                SrcLoc l = loc(p);
                advance(p);                         /* consume 'update'  */
                const char *name = cur(p)->str_val;
                advance(p);                         /* consume ident     */
                advance(p);                         /* consume 'as'      */
                ASTTypeNode *target = parse_type_node(p);
                skip_newlines(p);
                ASTStmt *s = NEW_STMT(p);
                s->kind = STMT_UPDATE_CAST;
                s->loc  = l;
                s->update_cast.var_name    = name;
                s->update_cast.target_type = target;
                s->update_cast.new_offset  = 0;
                return s;
            }
        }
    }

    /* const variable declaration: const ident : type = expr */
    if (match(p, TOK_CONST)) {
        advance(p);
        return parse_var_decl(p, true);
    }

    /* Variable declaration: ident : type [= expr] */
    if (match(p, TOK_IDENT)) {
        Token *nxt = peek(p, 1);
        if (nxt && nxt->type == TOK_COLON) {
            Token *nxt2 = peek(p, 2);
            if (!nxt2 || (nxt2->type != TOK_FIELD && nxt2->type != TOK_ENUM))
                return parse_var_decl(p, false);
        }
    }

    /* return */
    if (match(p, TOK_RETURN))
        return parse_return(p);

    /* when (if) */
    if (match(p, TOK_WHEN))
        return parse_if(p);

    /* @flag before loop keyword */
    if (match(p, TOK_FLAG)) {
        const char *flag = cur(p)->str_val;
        advance(p);
        if (match(p, TOK_WHILE))  return parse_while(p, flag);
        if (match(p, TOK_REPEAT)) return parse_repeat(p, flag);
        if (match(p, TOK_FOR))    return parse_for(p, flag);
        parse_error(p, "'@%s' must be followed by while, repeat, loop, or for", flag);
    }

    /* while */
    if (match(p, TOK_WHILE))
        return parse_while(p, NULL);

    /* repeat / loop */
    if (match(p, TOK_REPEAT))
        return parse_repeat(p, NULL);

    /* match */
    if (match(p, TOK_MATCH))
        return parse_match(p);

    /* for */
    if (match(p, TOK_FOR))
        return parse_for(p, NULL);

    /* break / stop */
    if (match(p, TOK_BREAK)) {
        SrcLoc l = loc(p);
        advance(p);
        const char *flag = NULL;
        if (match(p, TOK_FLAG)) {
            flag = cur(p)->str_val;
            advance(p);
        }
        skip_newlines(p);
        ASTStmt *s = NEW_STMT(p);
        s->kind = STMT_BREAK;
        s->loc  = l;
        s->break_stmt.flag = flag;
        return s;
    }

    /* continue / skip */
    if (match(p, TOK_CONTINUE)) {
        SrcLoc l = loc(p);
        advance(p);
        const char *flag = NULL;
        if (match(p, TOK_FLAG)) {
            flag = cur(p)->str_val;
            advance(p);
        }
        skip_newlines(p);
        ASTStmt *s = NEW_STMT(p);
        s->kind = STMT_CONTINUE;
        s->loc  = l;
        s->continue_stmt.flag = flag;
        return s;
    }

    /* write / writeln */
    if (match2(p, TOK_WRITE, TOK_WRITELN))
        return parse_write(p);

    /* syscall(args...) */
    if (match(p, TOK_SYSCALL)) {
        SrcLoc l = loc(p);
        advance(p);
        expect(p, TOK_LPAREN);
        PtrVec args;
        ptrvec_init(&args);
        if (!match(p, TOK_RPAREN)) {
            ptrvec_push(&args, parse_expression(p), p->arena);
            while (match(p, TOK_COMMA)) {
                advance(p);
                ptrvec_push(&args, parse_expression(p), p->arena);
            }
        }
        expect(p, TOK_RPAREN);
        skip_newlines(p);
        ASTStmt *s = NEW_STMT(p);
        s->kind = STMT_SYSCALL;
        s->loc  = l;
        s->syscall.args      = (ASTExpr **)args.items;
        s->syscall.arg_count = args.count;
        return s;
    }

    /* Expression-based (assignment, compound assign, bare expr) */
    return parse_expr_statement(p);
}

/* ═════════════════════════════════════════════════════════════
 * Definition parsing
 * ═════════════════════════════════════════════════════════════ */

static ASTParam parse_single_param(Parser *p)
{
    ASTParam param;
    memset(&param, 0, sizeof(param));
    param.loc = loc(p);
    param.is_update = false;

    if (match(p, TOK_UPDATE)) {
        param.is_update = true;
        advance(p);
    } else if (match(p, TOK_COPY)) {
        param.is_copy = true;
        advance(p);
    }

    param.name = expect(p, TOK_IDENT)->str_val;
    expect(p, TOK_COLON);
    param.type_node = parse_type_node(p);
    return param;
}

static void parse_params(Parser *p, ASTParam **out_params, int *out_count)
{
    PtrVec params;
    ptrvec_init(&params);

    if (match(p, TOK_RPAREN)) {
        *out_params = NULL;
        *out_count  = 0;
        return;
    }
    ASTParam *first = ARENA_NEW(p->arena, ASTParam);
    *first = parse_single_param(p);
    ptrvec_push(&params, first, p->arena);

    while (match(p, TOK_COMMA)) {
        advance(p);
        ASTParam *next = ARENA_NEW(p->arena, ASTParam);
        *next = parse_single_param(p);
        ptrvec_push(&params, next, p->arena);
    }

    /* Copy into contiguous arena array */
    *out_count  = params.count;
    *out_params = (ASTParam *)arena_alloc(p->arena, (size_t)params.count * sizeof(ASTParam));
    for (int i = 0; i < params.count; i++)
        (*out_params)[i] = *(ASTParam *)params.items[i];
}

static ASTFunction parse_function(Parser *p)
{
    ASTFunction fn;
    memset(&fn, 0, sizeof(fn));
    fn.loc  = loc(p);
    fn.file = p->file;

    expect(p, TOK_FUNC);
    fn.name = expect(p, TOK_IDENT)->str_val;
    expect(p, TOK_LPAREN);
    parse_params(p, &fn.params, &fn.param_count);
    expect(p, TOK_RPAREN);

    /* Return type: -> type   or just type before colon */
    fn.return_type = NULL;
    if (match(p, TOK_ARROW)) {
        advance(p);
        fn.return_type = parse_type_node(p);
    } else if (!match(p, TOK_COLON)) {
        fn.return_type = parse_type_node(p);
    }

    expect(p, TOK_COLON);
    skip_newlines(p);
    parse_block(p, &fn.body, &fn.body_count);
    return fn;
}

/* ---- Field definitions ---- */

static ASTFieldMember parse_field_member(Parser *p);  /* forward */

static void parse_field_members(Parser *p, ASTFieldMember **out, int *out_count)
{
    expect(p, TOK_INDENT);
    PtrVec members;
    ptrvec_init(&members);
    while (!match(p, TOK_DEDENT)) {
        if (at_end(p))
            parse_error(p, "unexpected EOF in field definition");
        if (match(p, TOK_NEWLINE)) { advance(p); continue; }
        ASTFieldMember *m = ARENA_NEW(p->arena, ASTFieldMember);
        *m = parse_field_member(p);
        ptrvec_push(&members, m, p->arena);
    }
    expect(p, TOK_DEDENT);

    *out_count = members.count;
    *out = (ASTFieldMember *)arena_alloc(p->arena, (size_t)members.count * sizeof(ASTFieldMember));
    for (int i = 0; i < members.count; i++)
        (*out)[i] = *(ASTFieldMember *)members.items[i];
}

static bool skip_const(Parser *p)
{
    if (!match(p, TOK_CONST)) return false;
    advance(p);
    return true;
}

static ASTFieldMember parse_field_member(Parser *p)
{
    ASTFieldMember m;
    memset(&m, 0, sizeof(m));
    m.is_const = skip_const(p);
    m.loc  = loc(p);
    m.name = expect(p, TOK_IDENT)->str_val;
    expect(p, TOK_COLON);

    /* Inline nested field: name: field: */
    if (match(p, TOK_FIELD)) {
        advance(p);
        expect(p, TOK_COLON);
        skip_newlines(p);
        ASTTypeNode *t = ARENA_NEW(p->arena, ASTTypeNode);
        t->kind = TYPE_NODE_SIMPLE;
        t->simple.name = "field";
        m.type_node = t;
        parse_field_members(p, &m.inline_members, &m.inline_count);
        return m;
    }

    /* Array type in field: (type; size) */
    if (match(p, TOK_LPAREN)) {
        /* Check for array-of-inline-fields: (field; N): [...] */
        Token *nxt = peek(p, 1);
        if (nxt && nxt->type == TOK_FIELD) {
            advance(p); /* ( */
            advance(p); /* field */
            expect(p, TOK_SEMICOLON);
            int size = (int)expect(p, TOK_INT_LIT)->int_val;
            if (size <= 0)
                parse_error(p, "array size must be positive");
            expect(p, TOK_RPAREN);
            expect(p, TOK_COLON);

            /* Parse inline [...] block */
            expect(p, TOK_LBRACKET);
            skip_newlines(p);
            PtrVec inline_m;
            ptrvec_init(&inline_m);
            while (!match(p, TOK_RBRACKET)) {
                if (at_end(p))
                    parse_error(p, "unexpected EOF in inline field array");
                if (match3(p, TOK_NEWLINE, TOK_INDENT, TOK_DEDENT)) { advance(p); continue; }
                ASTFieldMember *im = ARENA_NEW(p->arena, ASTFieldMember);
                *im = parse_field_member(p);
                ptrvec_push(&inline_m, im, p->arena);
            }
            expect(p, TOK_RBRACKET);
            skip_newlines(p);

            ASTTypeNode *elem_t = ARENA_NEW(p->arena, ASTTypeNode);
            elem_t->kind = TYPE_NODE_SIMPLE;
            elem_t->simple.name = "field";
            ASTTypeNode *arr_t = ARENA_NEW(p->arena, ASTTypeNode);
            arr_t->kind = TYPE_NODE_ARRAY;
            arr_t->array.elem = elem_t;
            arr_t->array.size = size;
            m.type_node = arr_t;
            m.inline_count = inline_m.count;
            m.inline_members = (ASTFieldMember *)arena_alloc(p->arena, (size_t)inline_m.count * sizeof(ASTFieldMember));
            for (int i = 0; i < inline_m.count; i++)
                m.inline_members[i] = *(ASTFieldMember *)inline_m.items[i];
            return m;
        }

        /* Regular array member */
        m.type_node = parse_array_type(p);
        if (match(p, TOK_ASSIGN)) {
            advance(p);
            m.default_value = parse_expression(p);
        }
        skip_newlines(p);
        return m;
    }

    /* Scalar member */
    m.type_node = parse_type_node(p);
    if (match(p, TOK_ASSIGN)) {
        advance(p);
        m.default_value = parse_expression(p);
    }
    skip_newlines(p);
    return m;
}

static ASTFieldDef parse_field_def(Parser *p)
{
    ASTFieldDef def;
    memset(&def, 0, sizeof(def));
    def.loc  = loc(p);
    def.file = p->file;
    def.name = expect(p, TOK_IDENT)->str_val;
    expect(p, TOK_COLON);
    expect(p, TOK_FIELD);
    expect(p, TOK_COLON);
    skip_newlines(p);
    parse_field_members(p, &def.members, &def.member_count);
    return def;
}

/* ---- Enum definitions ---- */

static ASTEnumDef parse_enum_def(Parser *p)
{
    ASTEnumDef def;
    memset(&def, 0, sizeof(def));
    def.loc  = loc(p);
    def.file = p->file;
    def.name = expect(p, TOK_IDENT)->str_val;
    expect(p, TOK_COLON);
    expect(p, TOK_ENUM);

    /* Optional underlying type */
    def.underlying_type = "i32";
    if (p->cur && is_type_token(p->cur->type)) {
        def.underlying_type = type_token_str(p->cur->type);
        advance(p);
    }

    expect(p, TOK_COLON);
    skip_newlines(p);

    /* Parse variants */
    expect(p, TOK_INDENT);
    PtrVec variants;
    ptrvec_init(&variants);
    int next_val = 0;
    while (!match(p, TOK_DEDENT)) {
        if (at_end(p))
            parse_error(p, "unexpected EOF in enum definition");
        if (match(p, TOK_NEWLINE)) { advance(p); continue; }

        ASTEnumVariant *v = ARENA_NEW(p->arena, ASTEnumVariant);
        skip_const(p);  /* allowed, but a variant never changes anyway */
        v->loc  = loc(p);
        v->name = expect(p, TOK_IDENT)->str_val;
        v->has_value = false;

        if (match(p, TOK_ASSIGN)) {
            advance(p);
            if (!match(p, TOK_INT_LIT))
                parse_error(p, "expected integer literal for enum variant value");
            if (cur(p)->int_val > INT_MAX || cur(p)->int_val < INT_MIN)
                parse_error(p, "enum variant value out of range");
            v->value     = (int)cur(p)->int_val;
            v->has_value = true;
            next_val = v->value + 1;
            advance(p);
        } else {
            v->value = next_val++;
            v->has_value = false;
        }

        /* Check for duplicate variant names and values */
        for (int j = 0; j < variants.count; j++) {
            ASTEnumVariant *prev = (ASTEnumVariant *)variants.items[j];
            if (strcmp(prev->name, v->name) == 0)
                parse_error(p, "duplicate enum variant name '%s'", v->name);
            if (prev->value == v->value)
                parse_error(p, "duplicate enum variant value %d (in '%s' and '%s')",
                            v->value, prev->name, v->name);
        }

        skip_newlines(p);
        ptrvec_push(&variants, v, p->arena);
    }
    expect(p, TOK_DEDENT);

    def.variant_count = variants.count;
    def.variants = (ASTEnumVariant *)arena_alloc(p->arena, (size_t)variants.count * sizeof(ASTEnumVariant));
    for (int i = 0; i < variants.count; i++)
        def.variants[i] = *(ASTEnumVariant *)variants.items[i];
    return def;
}

/* ═════════════════════════════════════════════════════════════
 * Imports
 *
 *   import path/to/file.axis [as name]
 *   import name [as name], ... from path/to/file.axis
 * ═════════════════════════════════════════════════════════════ */

static const char *parse_import_as(Parser *p, const char *name)
{
    if (!match(p, TOK_AS)) return name;
    advance(p);
    if (!match(p, TOK_IDENT))
        parse_error(p, "expected a name after 'as', got %s", cur_text(p));
    return expect(p, TOK_IDENT)->str_val;
}

static void no_quotes(Parser *p)
{
    parse_error(p, "write the file name without quotes: import geometry.axis");
}

/* The path without ".axis"; *last becomes the name of the file without
 * folders. */
static const char *parse_import_path(Parser *p, const char **last)
{
    if (match(p, TOK_STRING_LIT)) no_quotes(p);
    if (match(p, TOK_DOT) && peek(p, 1)->type == TOK_SLASH)
        parse_error(p, "imports are always relative to this file, "
                       "write it without './'");
    const char *path = "";
    for (;;) {
        Token *t = cur(p);
        bool   up = t->type == TOK_DOTDOT;
        if (!up && t->type != TOK_IDENT)
            parse_error(p, "expected the name of a file, got %s", cur_text(p));
        size_t len  = strlen(path) + (size_t)t->length + 2;
        char  *next = arena_alloc(p->arena, len);
        snprintf(next, len, "%s%s%.*s", path, *path ? "/" : "",
                 t->length, t->start);
        path  = next;
        *last = t->str_val;
        advance(p);
        if (!match(p, TOK_SLASH)) {
            if (up)
                parse_error(p, "expected '/' and the name of a file after '..'");
            return path;
        }
        advance(p);
    }
}

/* Report an error at an earlier token */
static void go_back(Parser *p, int pos)
{
    p->pos = pos;
    p->cur = &p->tokens[pos];
}

/* The source text from one token to another one.  They must not be strings,
 * these do not point into the text of the file. */
static const char *text_between(Parser *p, int first, int last)
{
    const char *start = p->tokens[first].start;
    const char *end   = p->tokens[last].start + p->tokens[last].length;
    return arena_strndup(p->arena, start, (size_t)(end - start));
}

/* ".axis" behind the path.  The import starts at token first, the path at
 * token file.  Returns false if something else follows that is no ending. */
static bool parse_import_ending(Parser *p, const ASTImport *imp, int first,
                                int file)
{
    bool         is_names = imp->name_count > 0;
    bool         has_dot  = match(p, TOK_DOT);
    const Token *ending   = peek(p, has_dot);

    if (has_dot && at_name(p, 1, "axis")) {
        advance(p);
        advance(p);
        for (int i = file + 1; i < p->pos; i++) {
            const Token *before = &p->tokens[i - 1];
            if (p->tokens[i].start == before->start + before->length) continue;
            go_back(p, i);
            parse_error(p, "write the file without spaces: %s.axis", imp->path);
        }
        if (!is_names && match(p, TOK_DOT) && peek(p, 1)->type == TOK_IDENT) {
            advance(p);
            parse_error(p, "write 'import %.*s from %s.axis' for a single name",
                        cur(p)->length, cur(p)->start, imp->path);
        }
        return true;
    }

    /* Missing or not in lower case: show the right line */
    bool is_upper = has_dot && ending->type == TOK_IDENT &&
                    same_ignoring_case(ending->str_val, "axis");
    const Token *next = is_upper ? ending + 1 : ending;
    if (is_upper || next->type == TOK_NEWLINE || next->type == TOK_EOF ||
        next->type == TOK_AS) {
        bool has_as = !is_names && next->type == TOK_AS &&
                      next[1].type == TOK_IDENT;
        /* import shapes//circle.axis */
        const char *end = next[-1].start + next[-1].length;
        bool is_comment = strncmp(end, "//", 2) == 0 && isalnum((unsigned char)end[2]);
        go_back(p, file);
        parse_error(p, "write '%s %s.axis%s%s', %s%s",
                    text_between(p, first, file - 1), imp->path,
                    has_as ? " as " : "", has_as ? next[1].str_val : "",
                    is_upper ? "the ending is always in lower case"
                             : "with the ending of the file",
                    is_comment ? " ('//' starts a comment)" : "");
    }
    if (!has_dot) return false;
    if (ending->type == TOK_STRING_LIT) {
        advance(p);
        no_quotes(p);
    }

    /* Another ending, or a dot in front of the last part */
    int last = p->pos + 1;
    while (p->tokens[last + 1].type == TOK_DOT && is_word(&p->tokens[last + 2]))
        last += 2;
    const Token *end = &p->tokens[last];
    if (end[1].type == TOK_SLASH ||
        (end->type == TOK_IDENT && strcmp(end->str_val, "axis") == 0))
        parse_error(p, "the names of files and folders cannot have a '.', "
                       "folders are separated by '/': "
                       "import shapes/circle.axis");
    const char *name = text_between(p, file, last);
    go_back(p, file);
    parse_error(p, "'%s' cannot be imported, only files with the ending "
                   "'.axis'", name);
    return false; /* unreachable */
}

/* The lexer leaves out characters that it does not know.  Is there one in the
 * rest of the line? */
static bool has_unknown_character(Parser *p)
{
    for (const Token *t = cur(p); t->type != TOK_NEWLINE &&
                                  t->type != TOK_EOF; t++) {
        if (t->type == TOK_STRING_LIT || t[1].type == TOK_STRING_LIT)
            return false;       /* does not point into the text of the file */
        const char *c = t->start + t->length;
        c += strspn(c, " \t\r\n");
        if (c < t[1].start && *c != '/' && *c != '#') return true;
    }
    return false;
}

static ASTImport *parse_import(Parser *p)
{
    ASTImport *imp = ARENA_NEW(p->arena, ASTImport);
    if (has_unknown_character(p)) {
        while (!at_end(p) && !match(p, TOK_NEWLINE)) advance(p);
        imp->path      = "";
        imp->is_broken = true;
        return imp;
    }
    int first = p->pos;
    advance(p); /* import */

    if (match(p, TOK_STAR))
        parse_error(p, "'*' does not exist, list the names: "
                       "import a, b from file.axis");

    if (match2(p, TOK_LPAREN, TOK_LBRACE) || match(p, TOK_LBRACKET))
        parse_error(p, "write the names without brackets: "
                       "import a, b from file.axis");

    /* Single names, if a comma or another word follows the first one */
    Token *t = peek(p, 1);
    if (t && t->type == TOK_AS) t = peek(p, 3);
    if (at_name(p, 1, "from") ||
        (match(p, TOK_IDENT) && t && (t->type == TOK_COMMA || is_word(t)))) {
        PtrVec names;
        ptrvec_init(&names);
        for (;;) {
            if (!match(p, TOK_IDENT))
                parse_error(p, "expected a name to import, got %s", cur_text(p));
            ASTImportName *n = ARENA_NEW(p->arena, ASTImportName);
            n->loc   = loc(p);
            n->name  = cur(p)->str_val;
            advance(p);
            n->local = parse_import_as(p, n->name);
            ptrvec_push(&names, n, p->arena);
            if (!match(p, TOK_COMMA)) break;
            advance(p);
        }
        if (!at_name(p, 0, "from"))
            parse_error(p, "expected 'from' and a file after the names: "
                           "import a, b from file.axis");
        advance(p);
        imp->name_count = names.count;
        imp->names = arena_alloc(p->arena,
                                 (size_t)names.count * sizeof(ASTImportName));
        for (int i = 0; i < names.count; i++)
            imp->names[i] = *(ASTImportName *)names.items[i];
    }

    const char *last;
    int  file = p->pos;
    imp->loc  = loc(p);
    imp->path = parse_import_path(p, &last);
    bool has_ending = parse_import_ending(p, imp, first, file);
    if (imp->name_count == 0)
        imp->local = parse_import_as(p, last);
    if (match(p, TOK_COMMA))
        parse_error(p, "write every file in a line of its own");
    if (!at_end(p) && !match(p, TOK_NEWLINE))
        parse_error(p, "unexpected %s after the import%s", cur_text(p),
                    has_ending ? "" : " (file names can only have letters, "
                                      "digits and '_')");
    return imp;
}

/* ═════════════════════════════════════════════════════════════
 * Public API
 * ═════════════════════════════════════════════════════════════ */

void parser_init(Parser *p, Token *tokens, int token_count,
                 Arena *arena, const SourceFile *file)
{
    memset(p, 0, sizeof(*p));
    p->tokens      = tokens;
    p->token_count = token_count;
    p->pos         = 0;
    p->cur         = (token_count > 0) ? &tokens[0] : NULL;
    p->arena       = arena;
    p->file        = file;
}

/* The optional first line of a file */
static ProgramMode parse_mode(Parser *p)
{
    /* Whether the rest is a script or not is unknown after a mistake, but it
     * can still be checked. */
    jmp_buf here;
    p->err_jmp = &here;
    if (p->check_mode && setjmp(here)) {
        while (!at_end(p) && !match(p, TOK_NEWLINE))
            advance(p);
        return MODE_SCRIPT;
    }

    if (!match(p, TOK_MODE)) return MODE_COMPILE;
    advance(p);
    bool is_script = match(p, TOK_SCRIPT);
    if (!is_script && !match(p, TOK_COMPILE))
        parse_error(p, "expected 'script' or 'compile' after 'mode'");
    advance(p);
    return is_script ? MODE_SCRIPT : MODE_COMPILE;
}

ASTProgram *parser_parse(Parser *p)
{
    skip_newlines(p);

    ASTProgram *prog = ARENA_NEW(p->arena, ASTProgram);
    prog->loc  = loc(p);
    prog->file = p->file;
    if (p->token_count > 0)
        prog->end_loc = p->tokens[p->token_count - 1].loc;

    prog->mode = parse_mode(p);

    /* Collect top-level items */
    PtrVec imports, funcs, stmts;
    ptrvec_init(&imports);
    ptrvec_init(&funcs);
    ptrvec_init(&stmts);

    /* Field and enum defs stored separately */
    PtrVec fields, enums;
    ptrvec_init(&fields);
    ptrvec_init(&enums);

    jmp_buf here;
    p->err_jmp = &here;

    while (!at_end(p)) {
        if (match(p, TOK_NEWLINE)) { advance(p); continue; }

        /* In check mode, wrap each top-level item in setjmp so we can
           recover from parse errors and keep going.                   */
        const int start = p->pos;
        if (p->check_mode && setjmp(here)) {
            p->err_jmp = &here;
            p->nesting = p->else_whens = 0;
            skip_broken(p, start);
            if (p->pos == start) advance(p);
            continue;
        }

        if (match(p, TOK_MODE)) {
            prog->mode = MODE_SCRIPT;   /* no further errors because of this */
            parse_error(p, "'mode' has to be the first line of the file");
        }
        if (at_name(p, 0, "from") && is_word(peek(p, 1)))
            parse_error(p, "write it the other way round: "
                           "import name from file.axis");
        if (at_import(p)) {
            if (p->seen_code) misplaced_import(p);
            ptrvec_push(&imports, parse_import(p), p->arena);
            p->imports      = (ASTImport **)imports.items;
            p->import_count = imports.count;
            continue;
        }
        p->seen_code = true;

        bool is_exported = at_export(p);
        if (is_exported) advance(p);

        /* Function definition */
        if (match(p, TOK_FUNC)) {
            ASTFunction *fn = ARENA_NEW(p->arena, ASTFunction);
            *fn = parse_function(p);
            fn->is_exported = is_exported;
            ptrvec_push(&funcs, fn, p->arena);
            continue;
        }

        /* Field or enum definition: [const] Ident : field/enum : ... */
        {
            bool   is_const = match(p, TOK_CONST);
            Token *name = peek(p, is_const), *colon = peek(p, is_const + 1);
            Token *kind = peek(p, is_const + 2);
            if (name && name->type == TOK_IDENT &&
                colon && colon->type == TOK_COLON &&
                kind && (kind->type == TOK_FIELD || kind->type == TOK_ENUM)) {
                skip_const(p);
                if (kind->type == TOK_FIELD) {
                    ASTFieldDef *fd = ARENA_NEW(p->arena, ASTFieldDef);
                    *fd = parse_field_def(p);
                    fd->is_const    = is_const;
                    fd->is_exported = is_exported;
                    ptrvec_push(&fields, fd, p->arena);
                } else {
                    ASTEnumDef *ed = ARENA_NEW(p->arena, ASTEnumDef);
                    *ed = parse_enum_def(p);
                    ed->is_exported = is_exported;
                    ptrvec_push(&enums, ed, p->arena);
                }
                skip_newlines(p);
                continue;
            }
        }

        if (is_exported)
            parse_error(p, "only functions, fields and enums can be exported");

        /* Script mode: top-level statements.  Whoever loads an imported file
         * has to reject them. */
        if (prog->mode == MODE_SCRIPT || p->is_imported) {
            ptrvec_push(&stmts, parse_statement(p), p->arena);
            skip_newlines(p);
            continue;
        }

        parse_error(p, "unexpected token in compile mode (only import, func, field, enum allowed)");
    }

    /* Flatten into program */
    prog->import_count = imports.count;
    prog->imports = arena_alloc(p->arena,
                                (size_t)imports.count * sizeof(ASTImport));
    for (int i = 0; i < imports.count; i++)
        prog->imports[i] = *(ASTImport *)imports.items[i];

    prog->func_count = funcs.count;
    prog->functions = (ASTFunction *)arena_alloc(p->arena, (size_t)funcs.count * sizeof(ASTFunction));
    for (int i = 0; i < funcs.count; i++)
        prog->functions[i] = *(ASTFunction *)funcs.items[i];

    prog->stmt_count  = stmts.count;
    prog->statements  = (ASTStmt **)stmts.items;

    prog->field_count = fields.count;
    prog->field_defs  = (ASTFieldDef *)arena_alloc(p->arena, (size_t)fields.count * sizeof(ASTFieldDef));
    for (int i = 0; i < fields.count; i++)
        prog->field_defs[i] = *(ASTFieldDef *)fields.items[i];

    prog->enum_count = enums.count;
    prog->enum_defs  = (ASTEnumDef *)arena_alloc(p->arena, (size_t)enums.count * sizeof(ASTEnumDef));
    for (int i = 0; i < enums.count; i++)
        prog->enum_defs[i] = *(ASTEnumDef *)enums.items[i];

    return prog;
}
