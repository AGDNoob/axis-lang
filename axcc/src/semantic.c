/*
 * semantic.c – AXIS multi-pass semantic analyser.
 *
 * Pass 0a: Collect field definitions
 * Pass 0b: Collect enum definitions
 * Pass 1 : Collect function signatures
 * Pass 1b: Analyse default values of members
 * Pass 2 : Analyse function bodies
 * Pass 3 : Analyse top-level statements
 *
 * Annotates AST nodes with inferred types and stack layout information.
 */

#include "axis_semantic.h"
#include "axis_error.h"
#include <stdarg.h>
#include <setjmp.h>

/* ═════════════════════════════════════════════════════════════
 * Forward declarations
 * ═════════════════════════════════════════════════════════════ */

static const char *analyze_expr(Semantic *s, ASTExpr *e);
static void        analyze_stmt(Semantic *s, ASTStmt *st);
static void        analyze_function(Semantic *s, ASTFunction *func);
static void        check_block_dead_code(Semantic *s, ASTStmt **stmts, int count);
static void        analyze_init(Semantic *s, ASTExpr *v, ASTTypeNode *node,
                                const char *what, SrcLoc loc);
static bool        block_always_leaves(ASTStmt **stmts, int count, bool jumps);

/* ═════════════════════════════════════════════════════════════
 * Error reporting
 * ═════════════════════════════════════════════════════════════ */

/* In a program with several files, names have their file in front of them.
 * Messages leave it out if it is the file that the message is about. */
static void sem_report(Semantic *s, DiagSeverity sev, SrcLoc loc,
                       const char *fmt, va_list ap)
{
    char msg[1024];
    vsnprintf(msg, sizeof(msg), fmt, ap);

    const char *prefix = s->file->prefix;
    size_t      len    = prefix ? strlen(prefix) : 0;
    for (char *at = msg; len > 0 && (at = strstr(at, prefix)); at++) {
        bool at_start = at == msg || strchr(" '[(", at[-1]);
        if (at_start && at[len] == '.' && at[len + 1] > ' ')
            memmove(at, at + len + 1, strlen(at + len + 1) + 1);
    }
    diag_report(sev, s->file->path, s->file->text, loc.line, loc.col, "%s", msg);
}

static void sem_error(Semantic *s, SrcLoc loc,
                      const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    sem_report(s, DIAG_ERROR, loc, fmt, ap);
    va_end(ap);
    s->error_count++;
    if (s->error_count >= 20) {
        diag_simple(DIAG_ERROR, "too many errors, aborting");
        exit(1);
    }
    if (s->check_mode) {
        longjmp(s->err_jmp, 1);
    }
    exit(1);
}

static void sem_warning(Semantic *s, SrcLoc loc, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    sem_report(s, DIAG_WARNING, loc, fmt, ap);
    va_end(ap);
}

/* ═════════════════════════════════════════════════════════════
 * Type helpers
 * ═════════════════════════════════════════════════════════════ */

static bool is_integer_type(const char *t)
{
    return type_is_integer(t);
}

static bool is_signed_type(const char *t)
{
    if (!t) return false;
    return strcmp(t,"i8")==0 || strcmp(t,"i16")==0 ||
           strcmp(t,"i32")==0 || strcmp(t,"i64")==0;
}

static bool is_scalar_type(const char *t)
{
    return type_is_builtin(t);
}

static int get_type_size(Semantic *s, const char *t)
{
    return type_size_of(&s->types, t);
}

static int align_up(int offset, int alignment)
{
    if (alignment <= 0) alignment = 1;
    return ((offset + alignment - 1) / alignment) * alignment;
}

static const char *type_name_of_node(ASTTypeNode *tn)
{
    return type_node_name(tn);
}

static bool same_type_node(const ASTTypeNode *a, const ASTTypeNode *b)
{
    if (!a || !b || a->kind != b->kind) return a == b;
    if (a->kind == TYPE_NODE_ARRAY)
        return a->array.size == b->array.size &&
               same_type_node(a->array.elem, b->array.elem);
    return strcmp(a->simple.name, b->simple.name) == 0;
}

/* An array can be copied or passed when the element types agree and the
 * source has at least as many elements as the destination reads. */
static void check_array_source(Semantic *s, const ASTTypeNode *dst,
                               const ASTTypeNode *src, const char *what,
                               SrcLoc loc)
{
    if (!src || src->kind != TYPE_NODE_ARRAY ||
        !same_type_node(dst->array.elem, src->array.elem))
        sem_error(s, loc, "%s: array element types do not match", what);
    if (src->array.size < dst->array.size)
        sem_error(s, loc, "%s: needs %d array elements, got %d",
                  what, dst->array.size, src->array.size);
}

/* Reserve stack space and return the slot's (negative) frame offset. */
static int alloc_slot(Semantic *s, int size)
{
    int alignment = size < 8 ? (size > 0 ? size : 1) : 8;
    s->stack_offset = align_up(s->stack_offset, alignment) + size;
    return -s->stack_offset;
}

/* ═════════════════════════════════════════════════════════════
 * Scope management
 * ═════════════════════════════════════════════════════════════ */

static Scope *new_scope(Semantic *s, Scope *parent)
{
    Scope *sc = ARENA_NEW(s->arena, Scope);
    sc->parent  = parent;
    sc->symbols = NULL;
    return sc;
}

static void enter_scope(Semantic *s)
{
    s->current_scope = new_scope(s, s->current_scope);
}

static void exit_scope(Semantic *s)
{
    assert(s->current_scope);
    /* Check for unused variables when in check mode with --unused */
    if (s->check_unused) {
        for (Symbol *sym = s->current_scope->symbols; sym; sym = sym->next) {
            if (!sym->used && !sym->is_param) {
                sem_warning(s, sym->def_loc,
                            "unused variable '%s'", sym->name);
            }
        }
    }
    s->current_scope = s->current_scope->parent;
}

static void scope_define(Semantic *s, Symbol *sym, SrcLoc loc)
{
    for (Symbol *p = s->current_scope->symbols; p; p = p->next) {
        if (strcmp(p->name, sym->name) == 0)
            sem_error(s, loc, "Symbol '%s' already defined in this scope",
                      sym->name);
    }
    sym->next = s->current_scope->symbols;
    s->current_scope->symbols = sym;
}

/* Does the variable still exist, or was it declared in a block that ended? */
static bool is_in_scope(const Scope *sc, const Symbol *sym)
{
    for (; sc; sc = sc->parent)
        for (const Symbol *p = sc->symbols; p; p = p->next)
            if (p == sym) return true;
    return false;
}

static Symbol *scope_lookup(Scope *sc, const char *name)
{
    for (; sc; sc = sc->parent)
        for (Symbol *sym = sc->symbols; sym; sym = sym->next)
            if (strcmp(sym->name, name) == 0) {
                sym->used = true;
                return sym;
            }
    return NULL;
}

/* ═════════════════════════════════════════════════════════════
 * Lookup helpers
 * ═════════════════════════════════════════════════════════════ */

static ASTFieldDef *find_field_def(Semantic *s, const char *name)
{
    return type_find_field(&s->types, name);
}

static ASTEnumDef *find_enum_def(Semantic *s, const char *name)
{
    return type_find_enum(&s->types, name);
}

/* Reject type names that do not exist, also inside array types. */
static void check_type_node(Semantic *s, const ASTTypeNode *node, SrcLoc loc)
{
    if (!node) return;
    if (node->kind == TYPE_NODE_ARRAY) {
        check_type_node(s, node->array.elem, loc);
        return;
    }
    const char *t = node->simple.name;
    if (!is_scalar_type(t) && !find_field_def(s, t) && !find_enum_def(s, t))
        sem_error(s, loc, "Unknown type: %s", t);
}

static void check_type_size(Semantic *s, const ASTTypeNode *node,
                            const char *name, SrcLoc loc)
{
    if (type_node_size(&s->types, node) > MAX_VARIABLES)
        sem_error(s, loc, "'%s' is too large, a program only has 8 MB for all "
                          "its variables", name);
}

/* Called after size bytes were reserved for a variable */
static void check_stack_size(Semantic *s, int size, const char *name, SrcLoc loc)
{
    if (s->stack_offset <= MAX_VARIABLES) return;
    s->stack_offset -= size;
    sem_error(s, loc, "no space left for '%s', a program only has 8 MB for all "
                      "its variables", name);
}

static FuncSig *find_func_sig(Semantic *s, const char *name)
{
    for (FuncSig *f = s->func_sigs; f; f = f->next)
        if (strcmp(f->name, name) == 0) return f;
    return NULL;
}

static Symbol *lookup_var(Semantic *s, const char *name, SrcLoc loc)
{
    Symbol *sym = scope_lookup(s->current_scope, name);
    if (!sym) sem_error(s, loc, "Undefined variable: %s", name);
    if (sym->has_error) longjmp(s->err_jmp, 1);
    return sym;
}

/* A script goes on after a wrong declaration. The lines that use the variable
 * are skipped without a message, there is nothing wrong with them. */
static void define_wrong_variable(Semantic *s, const ASTStmt *stmt)
{
    if (stmt->kind != STMT_VAR_DECL ||
        scope_lookup(s->global_scope, stmt->var_decl.name)) return;
    Symbol *sym = ARENA_NEW(s->arena, Symbol);
    sym->name      = stmt->var_decl.name;
    sym->type_name = "i32";
    sym->def_loc   = stmt->loc;
    sym->used      = true;
    sym->has_error = true;
    scope_define(s, sym, stmt->loc);
}

static FuncSig *lookup_func(Semantic *s, const char *name, SrcLoc loc)
{
    FuncSig *f = find_func_sig(s, name);
    if (!f) sem_error(s, loc, "Undefined function: %s", name);
    return f;
}

/* ═════════════════════════════════════════════════════════════
 * Symbol definition
 * ═════════════════════════════════════════════════════════════ */

static Symbol *define_symbol(Semantic *s, const char *name,
                             const char *type_name, bool is_mutable,
                             bool is_param, bool is_update,
                             ASTTypeNode *array_type, SrcLoc loc)
{
    /* Validate type */
    if (!is_scalar_type(type_name) &&
        strcmp(type_name, "array") != 0 &&
        !find_field_def(s, type_name) &&
        !find_enum_def(s, type_name))
    {
        sem_error(s, loc, "Unknown type: %s", type_name);
    }

    int offset = 0;
    if (!is_param) {
        int size = get_type_size(s, type_name);
        offset = alloc_slot(s, size);
        check_stack_size(s, size, name, loc);
    }

    Symbol *sym = ARENA_NEW(s->arena, Symbol);
    sym->name        = name;
    sym->type_name   = type_name;
    sym->is_mutable  = is_mutable;
    sym->stack_offset = offset;
    sym->is_param    = is_param;
    sym->is_update   = is_update;
    sym->array_type  = array_type;
    sym->next             = NULL;
    sym->used             = false;
    sym->input_flag_offset = NULL;
    sym->def_loc          = loc;

    scope_define(s, sym, loc);
    return sym;
}

static Symbol *define_array_symbol(Semantic *s, const char *name,
                                   ASTTypeNode *arr_type, bool is_mutable,
                                   int total_size, SrcLoc loc)
{
    s->stack_offset = align_up(s->stack_offset, 8);
    s->stack_offset += total_size;
    check_stack_size(s, total_size, name, loc);

    Symbol *sym = ARENA_NEW(s->arena, Symbol);
    sym->name        = name;
    sym->type_name   = "array";
    sym->is_mutable  = is_mutable;
    sym->stack_offset = -s->stack_offset;
    sym->is_param    = false;
    sym->is_update   = false;
    sym->array_type  = arr_type;
    sym->next             = NULL;
    sym->used             = false;
    sym->input_flag_offset = NULL;
    sym->def_loc          = loc;

    scope_define(s, sym, loc);
    return sym;
}

/* ═════════════════════════════════════════════════════════════
 * Literal coercion
 * ═════════════════════════════════════════════════════════════ */

static bool is_int_literal(const ASTExpr *e)
{
    return e->kind == EXPR_INT_LIT ||
           (e->kind == EXPR_UNARY && e->unary.op == TOK_MINUS &&
            e->unary.operand->kind == EXPR_INT_LIT);
}

/* Can the type hold the value of the literal (see is_int_literal)? */
static bool number_fits(Semantic *s, uint64_t number, const char *type)
{
    int bits = get_type_size(s, type) * 8 - is_signed_type(type);
    return bits == 64 || number >> bits == 0;
}

static bool literal_fits(Semantic *s, const ASTExpr *e, const char *type)
{
    bool     negative = e->kind == EXPR_UNARY;
    uint64_t digits   = (uint64_t)(negative ? e->unary.operand : e)->int_lit.value;

    if (negative)
        return digits == 0 ||
               (is_signed_type(type) && number_fits(s, digits - 1, type));
    return number_fits(s, digits, type);
}

static const char *coerce_literal(Semantic *s, ASTExpr *expr,
                                  const char *from, const char *to)
{
    if (strcmp(from, to) == 0) return from;

    if (expr->kind == EXPR_COPY) {
        const char *t = coerce_literal(s, expr->copy.expr, from, to);
        expr->inferred_type = t;
        return t;
    }

    /* input() reads whatever scalar type its target has */
    if (expr->kind == EXPR_INPUT && is_scalar_type(to)) {
        expr->inferred_type = to;
        return to;
    }

    if (is_integer_type(from) && is_int_literal(expr)) {
        /* integer literal (or -N) → target integer type */
        if (is_integer_type(to)) {
            if (!literal_fits(s, expr, to))
                sem_warning(s, expr->loc,
                            "number does not fit into '%s' and is cut off", to);
            expr->inferred_type = to;
            if (expr->kind == EXPR_UNARY)
                expr->unary.operand->inferred_type = to;
            return to;
        }
        /* literal 0/1 → bool */
        if (strcmp(to, "bool") == 0 && expr->kind == EXPR_INT_LIT &&
            (expr->int_lit.value == 0 || expr->int_lit.value == 1))
        {
            expr->inferred_type = "bool";
            return "bool";
        }
    }

    return from;
}

/* ═════════════════════════════════════════════════════════════
 * Token helpers for operator classification
 * ═════════════════════════════════════════════════════════════ */

static bool is_comparison_op(TokenType t)
{
    return t == TOK_EQ || t == TOK_NE ||
           t == TOK_LT || t == TOK_LE ||
           t == TOK_GT || t == TOK_GE;
}

static bool is_arithmetic_op(TokenType t)
{
    return t == TOK_PLUS || t == TOK_MINUS ||
           t == TOK_STAR || t == TOK_SLASH || t == TOK_PERCENT;
}

static bool is_bitwise_op(TokenType t)
{
    return t == TOK_AMP || t == TOK_PIPE || t == TOK_CARET;
}

static bool is_shift_op(TokenType t)
{
    return t == TOK_LSHIFT || t == TOK_RSHIFT;
}

static bool is_logical_op(TokenType t)
{
    return t == TOK_AND || t == TOK_OR;
}

/* ═════════════════════════════════════════════════════════════
 * Expression analysis  (each returns the inferred type string)
 * ═════════════════════════════════════════════════════════════ */

/* ── Identifier ─────────────────────────────────────────── */

static const char *analyze_identifier(Semantic *s, ASTExpr *e)
{
    Symbol *sym = lookup_var(s, e->ident.name, e->loc);
    e->inferred_type = sym->type_name;
    e->type_node     = sym->array_type;
    return sym->type_name;
}

/* ── Binary op ──────────────────────────────────────────── */

static const char *analyze_binop(Semantic *s, ASTExpr *e)
{
    const char *lt = analyze_expr(s, e->binary.left);
    const char *rt = analyze_expr(s, e->binary.right);
    TokenType   op = e->binary.op;

    /* Literal coercion when types differ */
    if (strcmp(lt, rt) != 0) {
        /* Two literals: the type of the one that needs more room */
        if (is_int_literal(e->binary.left) && is_int_literal(e->binary.right) &&
            !literal_fits(s, e->binary.right, lt))
            lt = coerce_literal(s, e->binary.left, lt, rt);
        if (is_integer_type(lt))
            rt = coerce_literal(s, e->binary.right, rt, lt);
        if (strcmp(lt, rt) != 0 && is_integer_type(rt))
            lt = coerce_literal(s, e->binary.left, lt, rt);
        if (strcmp(lt, rt) != 0)
            sem_error(s, e->loc,
                      "Type mismatch in binary operation: '%s' vs '%s'", lt, rt);
    }

    /* ── String operations ───────────────────────────────── */
    if (strcmp(lt, "str") == 0 && strcmp(rt, "str") == 0) {
        if (op == TOK_PLUS) {
            e->inferred_type = "str";
            return "str";
        }
        if (op == TOK_EQ || op == TOK_NE) {
            e->inferred_type = "bool";
            return "bool";
        }
        sem_error(s, e->loc,
                  "Unsupported operator for string operands");
    }

    if (is_comparison_op(op)) {
        if (!is_scalar_type(lt) && !find_enum_def(s, lt))
            sem_error(s, e->loc, "Cannot compare values of type '%s'", lt);
        e->inferred_type = "bool";
        return "bool";
    }
    if (is_arithmetic_op(op)) {
        if (!is_integer_type(lt))
            sem_error(s, e->loc, "Arithmetic operator requires integer operand, got '%s'", lt);
        e->inferred_type = lt;
        return lt;
    }
    if (is_bitwise_op(op)) {
        if (!is_integer_type(lt))
            sem_error(s, e->loc, "Bitwise operator requires integer operand, got '%s'", lt);
        e->inferred_type = lt;
        return lt;
    }
    if (is_shift_op(op)) {
        if (!is_integer_type(lt))
            sem_error(s, e->loc, "Shift operator requires integer operand, got '%s'", lt);
        e->inferred_type = lt;
        return lt;
    }
    if (is_logical_op(op)) {
        if (strcmp(lt, "bool") != 0)
            sem_error(s, e->loc, "Logical operator requires 'bool' operand, got '%s'", lt);
        if (strcmp(rt, "bool") != 0)
            sem_error(s, e->loc, "Logical operator requires 'bool' operand, got '%s'", rt);
        e->inferred_type = "bool";
        return "bool";
    }

    sem_error(s, e->loc, "Unsupported binary operator");
    return NULL; /* unreachable */
}

/* ── Unary op ───────────────────────────────────────────── */

static const char *analyze_unary(Semantic *s, ASTExpr *e)
{
    const char *ot = analyze_expr(s, e->unary.operand);

    if (e->unary.op == TOK_MINUS) {
        /* The smallest numbers: the digits alone only fit the next type */
        if (e->unary.operand->kind == EXPR_INT_LIT) {
            int64_t digits = e->unary.operand->int_lit.value;
            if (digits == INT64_MIN)              ot = "i64";
            if (digits == (int64_t)INT32_MAX + 1) ot = "i32";
            e->unary.operand->inferred_type = ot;
        }
        if (!is_signed_type(ot))
            sem_error(s, e->loc, "Unary minus requires signed integer, got '%s'", ot);
        e->inferred_type = ot;
        return ot;
    }
    if (e->unary.op == TOK_BANG || e->unary.op == TOK_NOT) {
        if (strcmp(ot, "bool") != 0)
            sem_error(s, e->loc, "Logical NOT requires 'bool', got '%s'", ot);
        e->inferred_type = "bool";
        return "bool";
    }

    sem_error(s, e->loc, "Unsupported unary operator");
    return NULL; /* unreachable */
}

/* ── Call ────────────────────────────────────────────────── */

/* Field constructor: Point(1, 2) fills the members in order, members without
 * an argument keep their default. */
static ASTFieldDef *constructed_field(Semantic *s, const ASTExpr *e)
{
    if (e->kind != EXPR_CALL || find_func_sig(s, e->call.name)) return NULL;
    return find_field_def(s, e->call.name);
}

static const char *analyze_constructor(Semantic *s, ASTExpr *e, ASTFieldDef *fd)
{
    if (e->call.arg_count > fd->member_count)
        sem_error(s, e->loc, "'%s' has %d members, got %d values",
                  fd->name, fd->member_count, e->call.arg_count);
    for (int i = 0; i < e->call.arg_count; i++) {
        char member[160];
        snprintf(member, sizeof(member), "Member '%s' of '%s'",
                 fd->members[i].name, fd->name);
        analyze_init(s, e->call.args[i], fd->members[i].type_node,
                     member, e->loc);
    }
    e->inferred_type = fd->name;
    return fd->name;
}

static const char *analyze_call(Semantic *s, ASTExpr *e)
{
    const char *name = e->call.name;

    ASTFieldDef *fd = constructed_field(s, e);
    if (fd) return analyze_constructor(s, e, fd);

    FuncSig *fs = lookup_func(s, name, e->loc);

    if (e->call.arg_count != fs->param_count)
        sem_error(s, e->loc, "'%s' expects %d args, got %d",
                  name, fs->param_count, e->call.arg_count);

    for (int i = 0; i < e->call.arg_count; i++) {
        char what[160];
        snprintf(what, sizeof(what), "Arg %d to '%s'", i + 1, name);
        analyze_init(s, e->call.args[i], fs->params[i].type_node, what, e->loc);

        /* Track update args (flag already in AST from parser) */
        if (e->call.update_flags && fs->params[i].is_update) {
            e->call.update_flags[i] = true;
            /* update arg must be a plain variable */
            if (e->call.args[i]->kind != EXPR_IDENT)
                sem_error(s, e->call.args[i]->loc,
                          "Argument %d to '%s' requires a variable "
                          "(parameter is 'update')", i + 1, name);
            else {
                Symbol *sym = lookup_var(s, e->call.args[i]->ident.name,
                                         e->call.args[i]->loc);
                if (!sym->is_mutable)
                    sem_error(s, e->call.args[i]->loc,
                              "Argument %d to '%s': variable '%s' must be "
                              "mutable for 'update' parameter",
                              i + 1, name, sym->name);
            }
        }
    }

    const char *rt = fs->return_type ? fs->return_type : "void";
    e->inferred_type = rt;
    return rt;
}

/* ── Index access  (shared helper) ──────────────────────── */

static ASTTypeNode *analyze_index_access_node(Semantic *s,
                                             ASTExpr *arr_expr,
                                             ASTExpr *idx_expr,
                                             SrcLoc loc)
{
    const char *at = analyze_expr(s, arr_expr);
    if (strcmp(at, "array") != 0 || !arr_expr->type_node)
        sem_error(s, loc, "Cannot index non-array: %s", at);

    const char *it = analyze_expr(s, idx_expr);
    if (!is_integer_type(it))
        sem_error(s, loc, "Array index must be integer, got %s", it);

    return arr_expr->type_node->array.elem;
}

/* Record the type of an expression that designates an element or member. */
static const char *set_expr_type(ASTExpr *e, ASTTypeNode *node)
{
    e->inferred_type = type_name_of_node(node);
    e->type_node     = node->kind == TYPE_NODE_ARRAY ? node : NULL;
    return e->inferred_type;
}

static const char *analyze_index_access(Semantic *s, ASTExpr *e)
{
    return set_expr_type(e, analyze_index_access_node(s, e->index.array,
                                                      e->index.index, e->loc));
}

/* ── Field access (shared helper) ─────────────────────────── */

static const char *analyze_enum_access(Semantic *s, ASTExpr *e);

static ASTTypeNode *analyze_member_type(Semantic *s, ASTExpr *obj,
                                        const char *member, SrcLoc loc)
{
    const char *ot = analyze_expr(s, obj);

    ASTFieldDef *fd = find_field_def(s, ot);
    if (!fd)
        sem_error(s, loc, "Cannot access member of non-field type '%s'", ot);

    ASTFieldMember *m = type_find_member(fd, member);
    if (!m)
        sem_error(s, loc, "Field '%s' has no member '%s'", ot, member);
    return m->type_node;
}

static const char *analyze_field_access(Semantic *s, ASTExpr *e)
{
    /* Check if this is enum-style dot access (EnumName.Variant).
       If so, convert the AST node from FIELD_ACCESS to ENUM_ACCESS
       so that the IR generator handles it correctly. */
    if (e->field_access.object->kind == EXPR_IDENT) {
        ASTEnumDef *ed = find_enum_def(s, e->field_access.object->ident.name);
        if (ed) {
            const char *ename  = e->field_access.object->ident.name;
            const char *vname  = e->field_access.member;
            e->kind = EXPR_ENUM_ACCESS;
            e->enum_access.enum_name = ename;
            e->enum_access.variant   = vname;
            return analyze_enum_access(s, e);
        }
    }
    return set_expr_type(e, analyze_member_type(s, e->field_access.object,
                                                e->field_access.member,
                                                e->loc));
}

/* ── Enum access  (EnumName::Variant) ───────────────────── */

static const char *analyze_enum_access(Semantic *s, ASTExpr *e)
{
    const char *en = e->enum_access.enum_name;
    ASTEnumDef *ed = find_enum_def(s, en);
    if (!ed) sem_error(s, e->loc, "Unknown enum: %s", en);

    for (int v = 0; v < ed->variant_count; v++)
        if (strcmp(ed->variants[v].name, e->enum_access.variant) == 0) {
            e->inferred_type = en;
            return en;
        }

    sem_error(s, e->loc, "Enum '%s' has no variant '%s'",
              en, e->enum_access.variant);
    return NULL; /* unreachable */
}

/* ── Array literal ──────────────────────────────────────── */

/* Array literal without a declared type: the first element decides. */
static const char *analyze_array_literal(Semantic *s, ASTExpr *e)
{
    if (e->array_lit.count == 0)
        sem_error(s, e->loc, "Empty array literal");

    ASTExpr *first = e->array_lit.elements[0];
    analyze_expr(s, first);

    ASTTypeNode *elem = first->type_node;
    if (!elem) {
        elem = ARENA_NEW(s->arena, ASTTypeNode);
        elem->kind        = TYPE_NODE_SIMPLE;
        elem->loc         = first->loc;
        elem->simple.name = first->inferred_type;
    }
    ASTTypeNode *arr = ARENA_NEW(s->arena, ASTTypeNode);
    arr->kind       = TYPE_NODE_ARRAY;
    arr->loc        = e->loc;
    arr->array.elem = elem;
    arr->array.size = e->array_lit.count;

    analyze_init(s, e, arr, "Array literal", e->loc);
    return "array";
}

/* ── Values stored into a typed location ──────────────────────
 *
 * Checks (and coerces) the value of a declaration, constructor argument,
 * member default, call argument or array element against the type of the
 * place it goes to.  `what` names that place in diagnostics. */

static void analyze_init(Semantic *s, ASTExpr *v, ASTTypeNode *node,
                         const char *what, SrcLoc loc)
{
    if (node->kind == TYPE_NODE_ARRAY) {
        if (v->kind == EXPR_ARRAY_LIT) {
            if (v->array_lit.count == 0)
                sem_error(s, v->loc, "Empty array literal");
            if (node->array.size == 0)
                node->array.size = v->array_lit.count;
            if (v->array_lit.count != node->array.size)
                sem_error(s, loc, "%s: size %d but %d elements",
                          what, node->array.size, v->array_lit.count);
            for (int i = 0; i < v->array_lit.count; i++) {
                char elem[64];
                snprintf(elem, sizeof(elem), "Array element %d", i);
                analyze_init(s, v->array_lit.elements[i], node->array.elem,
                             elem, v->loc);
            }
            v->inferred_type = "array";
            v->type_node     = node;
            return;
        }
        const char *vt = analyze_expr(s, v);
        if (strcmp(vt, "array") != 0)
            sem_error(s, loc, "%s: expected array, got %s", what, vt);
        if (node->array.size == 0)
            node->array.size = v->type_node->array.size;
        check_array_source(s, node, v->type_node, what, loc);
        return;
    }

    const char *expected = node->simple.name;

    const char *vt = analyze_expr(s, v);
    vt = coerce_literal(s, v, vt, expected);
    if (strcmp(vt, expected) != 0)
        sem_error(s, loc, "%s: expected %s, got %s", what, expected, vt);
}

/* ── Copy ─────────────────────────────────────────────────── */

static const char *analyze_copy(Semantic *s, ASTExpr *e)
{
    const char *t = analyze_expr(s, e->copy.expr);
    e->inferred_type = t;
    e->type_node     = e->copy.expr->type_node;
    return t;
}

/* ── Copy Cast (copy expr as TYPE) ──────────────────────── */

static const char *analyze_copy_cast(Semantic *s, ASTExpr *e)
{
    if (!s->in_vardecl_init)
        sem_error(s, e->loc,
                  "'copy...as' can only be used in variable declarations");

    const char *src_type = analyze_expr(s, e->copy_cast.expr);
    const char *tgt = type_name_of_node(e->copy_cast.target_type);

    if (!is_integer_type(src_type))
        sem_error(s, e->loc,
                  "copy...as source must be integer type, got '%s'", src_type);
    if (!is_integer_type(tgt))
        sem_error(s, e->loc,
                  "copy...as target must be integer type, got '%s'", tgt);

    int old_sz = get_type_size(s, src_type);
    int new_sz = get_type_size(s, tgt);

    if (strcmp(src_type, tgt) == 0)
        sem_warning(s, e->loc,
                    "cast from '%s' to '%s' has no effect",
                    src_type, tgt);

    if (new_sz < old_sz)
        sem_warning(s, e->loc,
                    "narrowing cast from '%s' to '%s'",
                    src_type, tgt);

    e->copy_cast.old_size      = old_sz;
    e->copy_cast.new_size      = new_sz;
    e->copy_cast.is_signed_src = is_signed_type(src_type);

    e->inferred_type = tgt;
    return tgt;
}

/* ── Expression dispatch ────────────────────────────────── */

static const char *analyze_expr(Semantic *s, ASTExpr *e)
{
    switch (e->kind) {
    case EXPR_INT_LIT:
        /* i32 unless the value needs more room.  The lexer keeps values
         * above INT64_MAX as their two's complement bit pattern. */
        e->inferred_type = e->int_lit.value < 0         ? "u64" :
                           e->int_lit.value > INT32_MAX ? "i64" : "i32";
        return e->inferred_type;

    case EXPR_STRING_LIT:
        e->inferred_type = "str";
        return "str";

    case EXPR_BOOL_LIT:
        e->inferred_type = "bool";
        return "bool";

    case EXPR_IDENT:
        return analyze_identifier(s, e);

    case EXPR_BINARY:
        return analyze_binop(s, e);

    case EXPR_UNARY:
        return analyze_unary(s, e);

    case EXPR_CALL:
        return analyze_call(s, e);

    case EXPR_INDEX:
        return analyze_index_access(s, e);

    case EXPR_FIELD_ACCESS:
        return analyze_field_access(s, e);

    case EXPR_ENUM_ACCESS:
        return analyze_enum_access(s, e);

    case EXPR_ARRAY_LIT:
        return analyze_array_literal(s, e);

    case EXPR_COPY:
        return analyze_copy(s, e);

    case EXPR_COPY_CAST:
        return analyze_copy_cast(s, e);

    case EXPR_RANGE:
        /* Range doesn't resolve to a single type */
        return "range";

    case EXPR_INPUT:
        /* Reads an i32 unless coerce_literal() finds a typed target */
        if (e->input.prompt &&
            strcmp(analyze_expr(s, e->input.prompt), "str") != 0)
            sem_error(s, e->loc, "input() prompt must be 'str', got '%s'",
                      e->input.prompt->inferred_type);
        e->inferred_type = "i32";
        return "i32";

    case EXPR_INPUT_FAILED: {
        const char *var_name = e->input_failed.var_name;
        Symbol *sym = lookup_var(s, var_name, e->loc);
        if (!sym->input_flag_offset || *sym->input_flag_offset == 0)
            sem_error(s, e->loc,
                      "%s_input_failed() used but '%s' was not assigned from input()",
                      var_name, var_name);
        sym->used = true;
        e->input_failed.input_flag_offset = *sym->input_flag_offset;
        e->inferred_type = "bool";
        return "bool";
    }
    }

    sem_error(s, e->loc, "Unsupported expression kind");
    return NULL; /* unreachable */
}

/* ═════════════════════════════════════════════════════════════
 * Statement analysis
 * ═════════════════════════════════════════════════════════════ */

/* Give a variable that receives input() a slot for its failed flag. */
static int mark_input(Semantic *s, Symbol *sym)
{
    if (*sym->input_flag_offset == 0)
        *sym->input_flag_offset = alloc_slot(s, 8);
    return *sym->input_flag_offset;
}

/* ── VarDecl ──────────────────────────────────────────────── */

static void analyze_array_vardecl(Semantic *s, ASTStmt *vd)
{
    ASTTypeNode *arr = vd->var_decl.type_node;
    assert(arr && arr->kind == TYPE_NODE_ARRAY);

    if (vd->var_decl.value) {
        ASTExpr *val = vd->var_decl.value;
        if (val->kind != EXPR_COPY && val->kind != EXPR_ARRAY_LIT)
            sem_error(s, vd->loc,
                      "Array '%s' must be initialised with array literal or copy",
                      vd->var_decl.name);
        char what[160];
        snprintf(what, sizeof(what), "Array '%s'", vd->var_decl.name);
        analyze_init(s, val, arr, what, vd->loc);
    } else {
        if (arr->array.size <= 0)
            sem_error(s, vd->loc,
                      "Array '%s' must have size or initialiser",
                      vd->var_decl.name);
    }

    int total = type_node_size(&s->types, arr);
    check_type_size(s, arr, vd->var_decl.name, vd->loc);
    Symbol *sym = define_array_symbol(s, vd->var_decl.name, arr,
                                      !vd->var_decl.is_const,
                                      total, vd->loc);
    vd->var_decl.stack_offset = sym->stack_offset;
    vd->var_decl.total_size   = total;
}

/* name: type = alias other
 * Both names use the same stack slot, so a change through one of them is
 * visible through the other. */
static void analyze_alias(Semantic *s, ASTStmt *vd)
{
    const char  *name  = vd->var_decl.name;
    ASTTypeNode *type  = vd->var_decl.type_node;
    ASTExpr     *value = vd->var_decl.value;

    if (value->kind != EXPR_IDENT)
        sem_error(s, vd->loc,
                  "'alias' needs the name of a variable: %s = alias other",
                  name);

    const char *vt = analyze_expr(s, value);
    const char *dt = type_name_of_node(type);
    if (strcmp(vt, dt) != 0)
        sem_error(s, vd->loc,
                  "Type mismatch in alias '%s': expected %s, got %s",
                  name, dt, vt);
    if (type->kind == TYPE_NODE_ARRAY) {
        if (type->array.size == 0)
            type->array.size = value->type_node->array.size;
        check_array_source(s, type, value->type_node, name, vd->loc);
    }

    Symbol *src = lookup_var(s, value->ident.name, vd->loc);
    if (vd->var_decl.is_const && src->is_mutable)
        sem_error(s, vd->loc,
                  "Cannot declare const alias of mutable variable '%s'",
                  src->name);

    Symbol *sym = ARENA_NEW(s->arena, Symbol);
    sym->name              = name;
    sym->type_name         = dt;
    sym->is_mutable        = src->is_mutable;
    sym->stack_offset      = src->stack_offset;
    sym->array_type        = type->kind == TYPE_NODE_ARRAY ? type : NULL;
    sym->input_flag_offset = src->input_flag_offset;
    sym->def_loc           = vd->loc;
    scope_define(s, sym, vd->loc);
    vd->var_decl.stack_offset = sym->stack_offset;
}

static void analyze_vardecl(Semantic *s, ASTStmt *vd)
{
    const char *decl_type = type_name_of_node(vd->var_decl.type_node);
    ASTExpr    *value     = vd->var_decl.value;
    bool is_mutable = !vd->var_decl.is_const;

    check_type_node(s, vd->var_decl.type_node, vd->loc);

    /* const requires initializer (fields/enums have implicit defaults) */
    if (vd->var_decl.is_const && !value
        && !find_field_def(s, decl_type) && !find_enum_def(s, decl_type))
        sem_error(s, vd->loc,
                  "const variable '%s' must have an initialiser",
                  vd->var_decl.name);

    if (vd->var_decl.is_alias) {
        analyze_alias(s, vd);
        return;
    }

    /* Array variable */
    if (vd->var_decl.type_node &&
        vd->var_decl.type_node->kind == TYPE_NODE_ARRAY)
    {
        analyze_array_vardecl(s, vd);
        return;
    }

    if (value) {
        if (value->kind == EXPR_INPUT && vd->var_decl.is_const)
            sem_error(s, vd->loc,
                      "const variable '%s' cannot use input()",
                      vd->var_decl.name);

        /* Array index access requires explicit copy */
        if (value->kind == EXPR_INDEX)
            sem_error(s, vd->loc,
                      "Array index access requires 'copy': %s = copy ...",
                      vd->var_decl.name);

        char what[160];
        snprintf(what, sizeof(what), "Type mismatch in '%s'",
                 vd->var_decl.name);
        s->in_vardecl_init = true;
        analyze_init(s, value, vd->var_decl.type_node, what, vd->loc);
        s->in_vardecl_init = false;
    }

    Symbol *sym = define_symbol(s, vd->var_decl.name, decl_type,
                                is_mutable, false, false, NULL, vd->loc);
    sym->input_flag_offset    = &vd->var_decl.input_flag_offset;
    vd->var_decl.stack_offset = sym->stack_offset;
    if (value && value->kind == EXPR_INPUT)
        mark_input(s, sym);
}

/* ── Assignment ───────────────────────────────────────────── */

/* Changing obj.member must not touch a const member on the way there. */
static void check_const_member(Semantic *s, ASTExpr *obj, const char *member,
                               SrcLoc loc)
{
    ASTFieldDef    *fd = find_field_def(s, obj->inferred_type);
    ASTFieldMember *m  = fd ? type_find_member(fd, member) : NULL;
    if (m && (fd->is_const || m->is_const))
        sem_error(s, loc, "Cannot assign to const member '%s' of '%s'",
                  member, fd->name);
}

static void check_const_path(Semantic *s, ASTExpr *e, SrcLoc loc)
{
    for (;;) {
        if (e->kind == EXPR_FIELD_ACCESS) {
            check_const_member(s, e->field_access.object,
                               e->field_access.member, loc);
            e = e->field_access.object;
        } else if (e->kind == EXPR_INDEX) {
            e = e->index.array;
        } else return;
    }
}

static const char *base_type_name(const ASTTypeNode *type)
{
    while (type->kind == TYPE_NODE_ARRAY) type = type->array.elem;
    return type->simple.name;
}

static bool has_const_member(Semantic *s, const char *type)
{
    ASTFieldDef *fd = find_field_def(s, type);
    if (!fd) return false;
    if (fd->is_const) return true;
    for (int i = 0; i < fd->member_count; i++)
        if (fd->members[i].is_const ||
            has_const_member(s, base_type_name(fd->members[i].type_node)))
            return true;
    return false;
}

/* A new value for the whole variable would change its const members too */
static void check_no_const_member(Semantic *s, const char *type, SrcLoc loc)
{
    if (has_const_member(s, type))
        sem_error(s, loc, "Cannot assign a new value of type '%s': it has "
                          "const members", type);
}

static void analyze_assignment(Semantic *s, ASTStmt *a)
{
    Symbol *sym = lookup_var(s, a->assign.name, a->loc);
    if (!sym->is_mutable)
        sem_error(s, a->loc,
                  "Cannot assign to immutable variable: %s", a->assign.name);
    const char *target = sym->type_name;
    check_no_const_member(s, sym->array_type ? base_type_name(sym->array_type)
                                             : target, a->loc);

    if (strcmp(sym->type_name, "array") == 0 &&
        a->assign.value->kind != EXPR_COPY)
    {
        sem_error(s, a->loc,
                  "Array assignment requires 'copy': %s = copy ...",
                  a->assign.name);
    }

    /* Array index access requires explicit copy */
    if (a->assign.value->kind == EXPR_INDEX) {
        sem_error(s, a->loc,
                  "Array index access requires 'copy': %s = copy ...",
                  a->assign.name);
    }

    const char *vt = analyze_expr(s, a->assign.value);
    vt = coerce_literal(s, a->assign.value, vt, target);
    if (strcmp(vt, target) != 0)
        sem_error(s, a->loc,
                  "Type mismatch assigning to '%s': expected %s, got %s",
                  a->assign.name, target, vt);
    if (sym->array_type)
        check_array_source(s, sym->array_type, a->assign.value->type_node,
                           a->assign.name, a->loc);
    if (a->assign.value->kind == EXPR_INPUT)
        a->assign.input_flag_offset = mark_input(s, sym);
}

/* The variable that an element or member expression belongs to */
static ASTExpr *root_object(ASTExpr *e)
{
    for (;;) {
        if (e->kind == EXPR_FIELD_ACCESS)  e = e->field_access.object;
        else if (e->kind == EXPR_INDEX)    e = e->index.array;
        else return e;
    }
}

static void check_modifiable(Semantic *s, ASTExpr *obj, const char *what,
                             SrcLoc loc)
{
    ASTExpr *root = root_object(obj);
    if (root->kind != EXPR_IDENT)
        sem_error(s, loc, "Cannot assign to a temporary value");
    Symbol *sym = lookup_var(s, root->ident.name, loc);
    /* Nested writes into a plain parameter have always been accepted;
     * they change the function's own copy. */
    if (!sym->is_mutable && (root == obj || !sym->is_param))
        sem_error(s, loc, "Cannot modify %s of immutable variable: %s",
                  what, sym->name);
}

static void check_assigned_type(Semantic *s, ASTTypeNode *target, ASTExpr *value,
                                const char *what, SrcLoc loc)
{
    check_no_const_member(s, base_type_name(target), loc);
    const char *expected = type_name_of_node(target);
    if (target->kind == TYPE_NODE_ARRAY && value->kind != EXPR_COPY)
        sem_error(s, loc, "Array assignment requires 'copy'");
    const char *vt = analyze_expr(s, value);
    vt = coerce_literal(s, value, vt, expected);
    if (strcmp(vt, expected) != 0)
        sem_error(s, loc, "Type mismatch in %s assignment: expected %s, got %s",
                  what, expected, vt);
    if (target->kind == TYPE_NODE_ARRAY)
        check_array_source(s, target, value->type_node, what, loc);
}

static void analyze_index_assignment(Semantic *s, ASTStmt *a)
{
    check_modifiable(s, a->index_assign.array, "elements", a->loc);
    ASTTypeNode *elem = analyze_index_access_node(
        s, a->index_assign.array, a->index_assign.index, a->loc);
    check_const_path(s, a->index_assign.array, a->loc);
    check_assigned_type(s, elem, a->index_assign.value, "array element", a->loc);
}

static void analyze_field_assignment(Semantic *s, ASTStmt *a)
{
    check_modifiable(s, a->field_assign.object, "fields", a->loc);
    ASTTypeNode *mt = analyze_member_type(
        s, a->field_assign.object, a->field_assign.member, a->loc);
    check_const_member(s, a->field_assign.object, a->field_assign.member, a->loc);
    check_const_path(s, a->field_assign.object, a->loc);
    check_assigned_type(s, mt, a->field_assign.value, "field", a->loc);
}

static void analyze_compound_assignment(Semantic *s, ASTStmt *ca)
{
    ASTExpr    *target = ca->compound_assign.target;
    const char *tt     = analyze_expr(s, target);

    if (target->kind == EXPR_IDENT) {
        Symbol *sym = lookup_var(s, target->ident.name, ca->loc);
        if (!sym->is_mutable)
            sem_error(s, ca->loc,
                      "Cannot assign to immutable variable: %s", sym->name);
    } else if (target->kind == EXPR_FIELD_ACCESS) {
        check_modifiable(s, target->field_access.object, "fields", ca->loc);
    } else if (target->kind == EXPR_INDEX) {
        check_modifiable(s, target->index.array, "elements", ca->loc);
    } else {
        sem_error(s, ca->loc, "Cannot assign to a temporary value");
    }
    check_const_path(s, target, ca->loc);

    if (!is_integer_type(tt))
        sem_error(s, ca->loc,
                  "Compound assignment requires numeric type, got %s", tt);

    /* A value of another integer type is converted to the target's type */
    const char *vt = analyze_expr(s, ca->compound_assign.value);
    vt = coerce_literal(s, ca->compound_assign.value, vt, tt);
    if (!is_integer_type(vt))
        sem_error(s, ca->loc,
                  "Compound assignment requires numeric value, got %s", vt);
}

/* ═════════════════════════════════════════════════════════════
 * 'update name as type' in branches and loops
 *
 * Every variable has one type at every place of the program, but it is not
 * known if a branch runs.  So the code below a branch gets the type that can
 * hold the values of all paths, and every path converts its value at its end.
 * The start of a loop also runs after its end: there the variable has the
 * largest type of the whole loop, from the first round on.
 * ═════════════════════════════════════════════════════════════ */

/* Can the integer type 'a' hold all values of 'b'? */
static bool type_holds(Semantic *s, const char *a, const char *b)
{
    int size_a = get_type_size(s, a), size_b = get_type_size(s, b);
    if (is_signed_type(a) == is_signed_type(b)) return size_a >= size_b;
    return is_signed_type(a) && size_a > size_b;
}

/* Give a variable another type and place, until undo_casts() */
static void change_type(Semantic *s, Symbol *sym, const char *type, int offset,
                        SrcLoc loc)
{
    if (s->cast_count == s->cast_cap) {
        int       cap = s->cast_cap ? s->cast_cap * 2 : 16;
        VarState *v   = arena_alloc(s->arena, (size_t)cap * sizeof(VarState));
        if (s->cast_count > 0)
            memcpy(v, s->casts, (size_t)s->cast_count * sizeof(VarState));
        s->casts    = v;
        s->cast_cap = cap;
    }
    s->casts[s->cast_count++] =
        (VarState){ sym, sym->type_name, sym->stack_offset, sym->cast_loc };
    sym->type_name    = type;
    sym->stack_offset = offset;
    sym->cast_loc     = loc;
}

/* All variables get the type back that they had when cast_count was 'mark' */
static void undo_casts(Semantic *s, int mark)
{
    while (s->cast_count > mark) {
        const VarState *v = &s->casts[--s->cast_count];
        v->sym->type_name    = v->type;
        v->sym->stack_offset = v->offset;
        v->sym->cast_loc     = v->loc;
    }
}

/* A cast may move the variable to a larger slot, an alias would stay behind */
static void check_no_alias(Semantic *s, const Symbol *sym, SrcLoc loc)
{
    for (const Scope *sc = s->current_scope; sc; sc = sc->parent)
        for (const Symbol *o = sc->symbols; o; o = o->next)
            if (o != sym && o->stack_offset == sym->stack_offset)
                sem_error(s, loc,
                          "cannot cast '%s': it shares its storage with '%s'",
                          sym->name, o->name);
}

static void add_join(Semantic *s, ASTStmt *st, const Symbol *sym)
{
    CastJoin *j = ARENA_NEW(s->arena, CastJoin);
    j->name   = sym->name;
    j->type   = sym->type_name;
    j->offset = sym->stack_offset;
    j->next   = st->joins;
    st->joins = j;
}

/* ── Branches ───────────────────────────────────────────── */

/* One way through a branch, with the variables whose type it changes */
typedef struct {
    VarState *vars;
    int       count;
    bool      leaves;       /* the code below the branch does not run then */
} Path;

static const VarState *changed_var(const Path *p, const Symbol *sym)
{
    for (int i = 0; i < p->count; i++)
        if (p->vars[i].sym == sym) return &p->vars[i];
    return NULL;
}

/* What a variable is at the end of a path, NULL if the path leaves */
static const VarState *path_var(const Path *p, const VarState *before)
{
    if (p->leaves) return NULL;
    const VarState *v = changed_var(p, before->sym);
    return v ? v : before;
}

static Path analyze_path(Semantic *s, ASTStmt **body, int count)
{
    int mark = s->cast_count;
    enter_scope(s);
    check_block_dead_code(s, body, count);
    for (int i = 0; i < count; i++)
        analyze_stmt(s, body[i]);
    exit_scope(s);

    Path p = { .leaves = block_always_leaves(body, count, true) };
    if (s->cast_count > mark)
        p.vars = arena_alloc(s->arena,
                             (size_t)(s->cast_count - mark) * sizeof(VarState));
    for (int i = mark; i < s->cast_count; i++) {
        Symbol *sym = s->casts[i].sym;
        if (!changed_var(&p, sym) && is_in_scope(s->current_scope, sym))
            p.vars[p.count++] = (VarState){ sym, sym->type_name,
                                            sym->stack_offset, sym->cast_loc };
    }
    undo_casts(s, mark);
    return p;
}

/* The type of one variable below a branch */
static void join_variable(Semantic *s, ASTStmt *st, const Path *paths, int n,
                          Symbol *sym)
{
    const VarState now  = { sym, sym->type_name, sym->stack_offset, sym->cast_loc };
    const VarState *best = NULL;
    for (int i = 0; i < n; i++) {
        const VarState *v = path_var(&paths[i], &now);
        if (v && (!best || !type_holds(s, best->type, v->type) ||
                  (v == &now && strcmp(best->type, now.type) == 0)))
            best = v;       /* the old place is best, if it has the type */
    }
    for (int i = 0; i < n; i++) {
        const VarState *v = path_var(&paths[i], &now);
        if (!v || type_holds(s, best->type, v->type)) continue;
        const VarState *cast = best == &now ? v : best;
        sem_error(s, cast->loc,
                  "cannot cast '%s' here: below this branch it could be "
                  "'%s' or '%s'. Use a new variable with 'copy %s as %s'",
                  sym->name, v->type, best->type, sym->name, cast->type);
    }
    change_type(s, sym, best->type, best->offset, best->loc);
    add_join(s, st, sym);
}

static void join_paths(Semantic *s, ASTStmt *st, const Path *paths, int n)
{
    int mark = s->cast_count;
    for (int i = 0; i < n; i++) {
        if (paths[i].leaves) continue;
        for (int k = 0; k < paths[i].count; k++) {
            Symbol *sym  = paths[i].vars[k].sym;
            bool    done = false;
            for (int c = mark; c < s->cast_count; c++)
                if (s->casts[c].sym == sym) done = true;
            if (!done) join_variable(s, st, paths, n, sym);
        }
    }
}

/* ── Loops ──────────────────────────────────────────────── */

/* All types that a variable has in a loop */
typedef struct LoopVar LoopVar;
struct LoopVar {
    Symbol     *sym;
    const char *types[8];
    SrcLoc      locs[8];
    int         count;
    LoopVar    *next;
};

/* Names that are other variables, because an inner block declares them */
typedef struct Hidden Hidden;
struct Hidden {
    const char   *name;
    const Hidden *next;
};

static void add_loop_type(Semantic *s, LoopVar **vars, const ASTStmt *cast)
{
    const char *type = type_name_of_node(cast->update_cast.target_type);
    Symbol     *sym  = scope_lookup(s->current_scope, cast->update_cast.var_name);
    if (!sym || !sym->is_mutable || !is_integer_type(sym->type_name) ||
        !is_integer_type(type))
        return;             /* analyze_update_cast() reports it */

    LoopVar *v = *vars;
    while (v && v->sym != sym) v = v->next;
    if (!v) {
        v = ARENA_NEW(s->arena, LoopVar);
        v->sym      = sym;
        v->types[0] = sym->type_name;
        v->locs[0]  = cast->loc;
        v->count    = 1;
        v->next     = *vars;
        *vars       = v;
    }
    for (int i = 0; i < v->count; i++)
        if (strcmp(v->types[i], type) == 0) return;
    v->types[v->count]  = type;
    v->locs[v->count++] = cast->loc;
}

static void collect_loop_types(Semantic *s, LoopVar **vars, ASTStmt **body,
                               int count, const Hidden *hidden)
{
    for (int i = 0; i < count; i++) {
        ASTStmt *st = body[i];
        switch (st->kind) {
        case STMT_VAR_DECL: {
            Hidden *h = ARENA_NEW(s->arena, Hidden);
            *h = (Hidden){ st->var_decl.name, hidden };
            hidden = h;
            break;
        }
        case STMT_UPDATE_CAST: {
            const Hidden *h = hidden;
            while (h && strcmp(h->name, st->update_cast.var_name) != 0) h = h->next;
            if (!h) add_loop_type(s, vars, st);
            break;
        }
        case STMT_IF:
            collect_loop_types(s, vars, st->if_stmt.body, st->if_stmt.body_count,
                               hidden);
            collect_loop_types(s, vars, st->if_stmt.else_body,
                               st->if_stmt.else_count, hidden);
            break;
        case STMT_WHILE:
            collect_loop_types(s, vars, st->while_loop.body,
                               st->while_loop.body_count, hidden);
            break;
        case STMT_REPEAT:
            collect_loop_types(s, vars, st->repeat_loop.body,
                               st->repeat_loop.body_count, hidden);
            break;
        case STMT_FOR: {
            Hidden h = { st->for_loop.var_name, hidden };
            collect_loop_types(s, vars, st->for_loop.body,
                               st->for_loop.body_count, &h);
            break;
        }
        case STMT_MATCH:
            for (int a = 0; a < st->match.arm_count; a++)
                collect_loop_types(s, vars, st->match.arms[a].body,
                                   st->match.arms[a].body_count, hidden);
            break;
        default:
            break;
        }
    }
}

/* Before the condition and the body: the types at the start of every round */
static void enter_loop_types(Semantic *s, ASTStmt *st, ASTStmt **body, int count)
{
    LoopVar *vars = NULL;
    collect_loop_types(s, &vars, body, count, NULL);

    for (LoopVar *v = vars; v; v = v->next) {
        int best = 0;
        for (int i = 1; i < v->count; i++)
            if (!type_holds(s, v->types[best], v->types[i])) best = i;
        for (int i = 0; i < v->count; i++)
            if (!type_holds(s, v->types[best], v->types[i])) {
                int cast = AXIS_MAX(best, i);
                sem_error(s, v->locs[cast],
                          "cannot cast '%s' here: in this loop it would be both "
                          "'%s' and '%s'. Use a new variable with 'copy %s as %s'",
                          v->sym->name, v->types[AXIS_MIN(best, i)], v->types[cast],
                          v->sym->name, v->types[cast]);
            }
        if (best > 0) {
            check_no_alias(s, v->sym, v->locs[best]);
            change_type(s, v->sym, v->types[best],
                        alloc_slot(s, get_type_size(s, v->types[best])),
                        v->locs[best]);
            v->sym->loop_type = true;
        }
        add_join(s, st, v->sym);
    }
}

/* ── Control flow ───────────────────────────────────────── */

static void analyze_return(Semantic *s, ASTStmt *r)
{
    if (!s->current_func)
        sem_error(s, r->loc, "'return' outside of function");

    FuncSig *fs = find_func_sig(s, s->current_func->name);
    assert(fs);

    if (r->return_stmt.value) {
        const char *vt = analyze_expr(s, r->return_stmt.value);
        if (!fs->return_type)
            sem_error(s, r->loc,
                      "Function has no return type but returns a value");
        vt = coerce_literal(s, r->return_stmt.value, vt, fs->return_type);
        if (strcmp(vt, fs->return_type) != 0)
            sem_error(s, r->loc,
                      "Return type mismatch: expected %s, got %s",
                      fs->return_type, vt);
    } else if (fs->return_type) {
        sem_error(s, r->loc,
                  "Function must return a value of type %s",
                  fs->return_type);
    }
}

static void analyze_if(Semantic *s, ASTStmt *st)
{
    const char *ct = analyze_expr(s, st->if_stmt.condition);
    if (strcmp(ct, "bool") != 0 && !is_integer_type(ct))
        sem_error(s, st->loc,
                  "'when' condition must be 'bool' or integer, got '%s'", ct);

    Path paths[2];
    paths[0] = analyze_path(s, st->if_stmt.body, st->if_stmt.body_count);
    paths[1] = st->if_stmt.else_body
        ? analyze_path(s, st->if_stmt.else_body, st->if_stmt.else_count)
        : (Path){ 0 };
    join_paths(s, st, paths, 2);
}

static void push_flag(Semantic *s, const char *flag, SrcLoc l)
{
    if (!flag) return;
    for (int i = 0; i < s->flag_count; i++)
        if (strcmp(s->flag_stack[i], flag) == 0)
            sem_error(s, l, "duplicate loop flag '@%s'", flag);
    if (s->flag_count >= MAX_FLAG_DEPTH)
        sem_error(s, l, "too many nested loop flags (max %d)", MAX_FLAG_DEPTH);
    s->flag_stack[s->flag_count++] = flag;
}

static void pop_flag(Semantic *s, const char *flag)
{
    if (!flag) return;
    s->flag_count--;
}

static void analyze_while(Semantic *s, ASTStmt *w)
{
    enter_loop_types(s, w, w->while_loop.body, w->while_loop.body_count);
    int mark = s->cast_count;

    const char *ct = analyze_expr(s, w->while_loop.condition);
    if (strcmp(ct, "bool") != 0 && !is_integer_type(ct))
        sem_error(s, w->loc,
                  "'while' condition must be 'bool' or integer, got '%s'", ct);

    push_flag(s, w->while_loop.flag, w->loc);
    s->loop_depth++;
    enter_scope(s);
    check_block_dead_code(s, w->while_loop.body, w->while_loop.body_count);
    for (int i = 0; i < w->while_loop.body_count; i++)
        analyze_stmt(s, w->while_loop.body[i]);
    exit_scope(s);
    undo_casts(s, mark);
    s->loop_depth--;
    pop_flag(s, w->while_loop.flag);
}

static void analyze_repeat(Semantic *s, ASTStmt *r)
{
    enter_loop_types(s, r, r->repeat_loop.body, r->repeat_loop.body_count);
    int mark = s->cast_count;

    push_flag(s, r->repeat_loop.flag, r->loc);
    s->loop_depth++;
    enter_scope(s);
    check_block_dead_code(s, r->repeat_loop.body, r->repeat_loop.body_count);
    for (int i = 0; i < r->repeat_loop.body_count; i++)
        analyze_stmt(s, r->repeat_loop.body[i]);
    exit_scope(s);
    undo_casts(s, mark);
    s->loop_depth--;
    pop_flag(s, r->repeat_loop.flag);
}

static void analyze_for(Semantic *s, ASTStmt *f)
{
    enter_scope(s);

    ASTExpr *it = f->for_loop.iterable;
    Symbol  *var;

    if (it->kind == EXPR_RANGE) {
        /* The start value decides the type of the loop variable */
        const char *vt = analyze_expr(s, it->range.start);
        const char *et = analyze_expr(s, it->range.end);
        if (!is_integer_type(vt))
            sem_error(s, f->loc, "Range start must be integer, got '%s'", vt);
        if (!is_integer_type(et))
            sem_error(s, f->loc, "Range end must be integer, got '%s'", et);
        if (is_int_literal(it->range.start) && is_int_literal(it->range.end) &&
            !literal_fits(s, it->range.end, vt))
            vt = coerce_literal(s, it->range.start, vt, et);
        coerce_literal(s, it->range.end, et, vt);
        if (it->range.step) {
            const char *pt = analyze_expr(s, it->range.step);
            if (!is_integer_type(pt))
                sem_error(s, f->loc, "Range step must be integer, got '%s'", pt);
            if (it->range.step->kind == EXPR_INT_LIT &&
                it->range.step->int_lit.value == 0)
                sem_error(s, f->loc, "Range step must not be 0");
            coerce_literal(s, it->range.step, pt, vt);
        }
        var = define_symbol(s, f->for_loop.var_name, vt,
                            false, false, false, NULL, f->loc);
    } else {
        const char *t = analyze_expr(s, it);
        if (strcmp(t, "array") != 0 || !it->type_node)
            sem_error(s, f->loc, "Cannot iterate over non-array: %s", t);
        ASTTypeNode *elem = it->type_node->array.elem;
        f->for_loop.elem_type   = elem;
        f->for_loop.array_count = it->type_node->array.size;
        var = elem->kind == TYPE_NODE_ARRAY
            ? define_array_symbol(s, f->for_loop.var_name, elem, false,
                                  type_node_size(&s->types, elem), f->loc)
            : define_symbol(s, f->for_loop.var_name, elem->simple.name,
                            false, false, false, NULL, f->loc);
    }
    f->for_loop.var_type   = var->type_name;
    f->for_loop.var_offset = var->stack_offset;

    /* The bounds are evaluated once before the loop, with the old types */
    enter_loop_types(s, f, f->for_loop.body, f->for_loop.body_count);
    int mark = s->cast_count;

    push_flag(s, f->for_loop.flag, f->loc);
    s->loop_depth++;
    check_block_dead_code(s, f->for_loop.body, f->for_loop.body_count);
    for (int i = 0; i < f->for_loop.body_count; i++)
        analyze_stmt(s, f->for_loop.body[i]);
    undo_casts(s, mark);
    s->loop_depth--;
    pop_flag(s, f->for_loop.flag);

    exit_scope(s);
}

static void analyze_match(Semantic *s, ASTStmt *m)
{
    const char *vt = analyze_expr(s, m->match.expr);
    if (!is_scalar_type(vt) && !find_enum_def(s, vt))
        sem_error(s, m->loc, "Cannot match on a value of type '%s'", vt);

    /* The last path is the one if no arm fits */
    int   n     = m->match.arm_count;
    Path *paths = arena_alloc(s->arena, (size_t)(n + 1) * sizeof(Path));

    bool has_wildcard = false;
    for (int a = 0; a < n; a++) {
        ASTMatchArm *arm = &m->match.arms[a];
        if (arm->is_wildcard) { has_wildcard = true; }
        if (!arm->is_wildcard && arm->pattern) {
            const char *pt = analyze_expr(s, arm->pattern);
            if (is_integer_type(vt))
                pt = coerce_literal(s, arm->pattern, pt, vt);
            if (strcmp(pt, vt) != 0) {
                sem_error(s, arm->loc,
                          "Match pattern type '%s' != value type '%s'", pt, vt);
            }
        }
        paths[a] = analyze_path(s, arm->body, arm->body_count);
    }
    paths[n].leaves = has_wildcard;
    join_paths(s, m, paths, n + 1);

    /* Warn if matching on an enum without exhaustive coverage */
    if (!has_wildcard) {
        ASTEnumDef *ed = find_enum_def(s, vt);
        if (ed) {
            for (int v = 0; v < ed->variant_count; v++) {
                bool covered = false;
                for (int a = 0; a < m->match.arm_count; a++) {
                    ASTMatchArm *arm = &m->match.arms[a];
                    if (arm->pattern) {
                        const char *vname = NULL;
                        if (arm->pattern->kind == EXPR_FIELD_ACCESS)
                            vname = arm->pattern->field_access.member;
                        else if (arm->pattern->kind == EXPR_ENUM_ACCESS)
                            vname = arm->pattern->enum_access.variant;
                        if (vname && strcmp(vname, ed->variants[v].name) == 0) {
                            covered = true;
                            break;
                        }
                    }
                }
                if (!covered) {
                    sem_warning(s, m->loc,
                                "match on enum '%s' missing variant '%s'",
                                vt, ed->variants[v].name);
                }
            }
        }
    }
}

static void analyze_write(Semantic *s, ASTStmt *w)
{
    const char *t = analyze_expr(s, w->write.value);
    if (!is_scalar_type(t) && !find_enum_def(s, t))
        sem_error(s, w->loc, "Cannot write a value of type '%s'", t);
}



/* ── Return-path completeness check ─────────────────────── */

/* Does the code below the statement never run, because it always returns?
 * With 'jumps' also because of stop and skip. */
static bool stmt_always_leaves(ASTStmt *st, bool jumps)
{
    switch (st->kind) {
    case STMT_RETURN:
        return true;
    case STMT_BREAK:
    case STMT_CONTINUE:
        return jumps;
    case STMT_IF:
        /* Both branches must exist and both must leave. */
        if (!st->if_stmt.else_body) return false;
        return block_always_leaves(st->if_stmt.body, st->if_stmt.body_count, jumps)
            && block_always_leaves(st->if_stmt.else_body, st->if_stmt.else_count,
                                   jumps);
    case STMT_MATCH:
        /* All arms must leave, and a wildcard arm must exist
         * (otherwise the match may not be exhaustive). */
        {
            bool has_wildcard = false;
            for (int i = 0; i < st->match.arm_count; i++) {
                if (st->match.arms[i].is_wildcard) has_wildcard = true;
                if (!block_always_leaves(st->match.arms[i].body,
                                         st->match.arms[i].body_count, jumps))
                    return false;
            }
            return has_wildcard;
        }
    default:
        return false;
    }
}

static bool block_always_leaves(ASTStmt **stmts, int count, bool jumps)
{
    for (int i = 0; i < count; i++) {
        if (stmt_always_leaves(stmts[i], jumps))
            return true;
    }
    return false;
}

/* ── Dead-code check for a statement block ──────────────── */

static void check_block_dead_code(Semantic *s, ASTStmt **stmts, int count)
{
    if (!s->check_dead) return;
    for (int i = 0; i < count; i++) {
        StmtKind k = stmts[i]->kind;
        if ((k == STMT_RETURN || k == STMT_BREAK || k == STMT_CONTINUE)
            && i + 1 < count)
        {
            sem_warning(s, stmts[i + 1]->loc,
                        "unreachable code after %s",
                        k == STMT_RETURN ? "return" :
                        k == STMT_BREAK  ? "break"  : "continue");
            break;  /* one warning per block is enough */
        }
    }
}

/* ── Update cast analysis ───────────────────────────────── */

static void analyze_update_cast(Semantic *s, ASTStmt *st)
{
    const char *name = st->update_cast.var_name;
    Symbol *sym = lookup_var(s, name, st->loc);

    if (!sym->is_mutable)
        sem_error(s, st->loc,
                  "cannot cast const variable '%s'", name);

    check_no_alias(s, sym, st->loc);

    const char *old_type = sym->type_name;
    const char *new_type = type_name_of_node(st->update_cast.target_type);

    if (!is_integer_type(old_type))
        sem_error(s, st->loc,
                  "cannot cast variable '%s' of non-integer type '%s'",
                  name, old_type);

    if (!is_integer_type(new_type))
        sem_error(s, st->loc,
                  "cannot cast to non-integer type '%s'", new_type);

    if (strcmp(old_type, new_type) == 0 && !sym->loop_type)
        sem_warning(s, st->loc,
                    "cast from '%s' to '%s' has no effect",
                    old_type, new_type);

    int old_sz = get_type_size(s, old_type);
    int new_sz = get_type_size(s, new_type);

    /* Narrowing warning */
    if (new_sz < old_sz)
        sem_warning(s, st->loc,
                    "narrowing cast from '%s' to '%s'",
                    old_type, new_type);

    /* Widening needs a larger stack slot, otherwise the existing one is used */
    st->update_cast.new_offset = new_sz > old_sz ? alloc_slot(s, new_sz)
                                                 : sym->stack_offset;
    change_type(s, sym, new_type, st->update_cast.new_offset, st->loc);
}

/* ── Statement dispatch ─────────────────────────────────── */

static void analyze_stmt(Semantic *s, ASTStmt *st)
{
    switch (st->kind) {
    case STMT_VAR_DECL:         analyze_vardecl(s, st);              break;
    case STMT_ASSIGN:           analyze_assignment(s, st);           break;
    case STMT_INDEX_ASSIGN:     analyze_index_assignment(s, st);     break;
    case STMT_FIELD_ASSIGN:     analyze_field_assignment(s, st);     break;
    case STMT_COMPOUND_ASSIGN:  analyze_compound_assignment(s, st);  break;
    case STMT_RETURN:           analyze_return(s, st);               break;
    case STMT_IF:               analyze_if(s, st);                   break;
    case STMT_WHILE:            analyze_while(s, st);                break;
    case STMT_REPEAT:           analyze_repeat(s, st);               break;
    case STMT_FOR:              analyze_for(s, st);                  break;
    case STMT_MATCH:            analyze_match(s, st);                break;
    case STMT_WRITE:            analyze_write(s, st);                break;

    case STMT_EXPR:
        if (st->expr_stmt.expr->kind == EXPR_ARRAY_LIT ||
            constructed_field(s, st->expr_stmt.expr))
            sem_error(s, st->loc, "This value is not used");
        analyze_expr(s, st->expr_stmt.expr);
        break;
    case STMT_SYSCALL:
        sem_error(s, st->loc, "'syscall' is not supported yet");
        break;

    case STMT_BREAK:
        if (s->loop_depth == 0)
            sem_error(s, st->loc, "'break' outside of loop");
        if (st->break_stmt.flag) {
            bool found = false;
            for (int i = 0; i < s->flag_count; i++)
                if (strcmp(s->flag_stack[i], st->break_stmt.flag) == 0)
                    { found = true; break; }
            if (!found)
                sem_error(s, st->loc, "Unknown loop flag '@%s'",
                          st->break_stmt.flag);
        }
        break;
    case STMT_CONTINUE:
        if (s->loop_depth == 0)
            sem_error(s, st->loc, "'continue' outside of loop");
        if (st->continue_stmt.flag) {
            bool found = false;
            for (int i = 0; i < s->flag_count; i++)
                if (strcmp(s->flag_stack[i], st->continue_stmt.flag) == 0)
                    { found = true; break; }
            if (!found)
                sem_error(s, st->loc, "Unknown loop flag '@%s'",
                          st->continue_stmt.flag);
        }
        break;
    case STMT_UPDATE_CAST:
        analyze_update_cast(s, st);
        break;
    }
}

/* ═════════════════════════════════════════════════════════════
 * Function analysis
 * ═════════════════════════════════════════════════════════════ */

static void analyze_function(Semantic *s, ASTFunction *func)
{
    s->current_func  = func;
    s->file          = func->file;
    s->stack_offset  = 0;
    s->cast_count    = 0;
    enter_scope(s);

    for (int i = 0; i < func->param_count; i++) {
        ASTParam *p = &func->params[i];
        bool is_mut = p->is_update || p->is_copy;
        const char *ptype = type_name_of_node(p->type_node);

        check_type_node(s, p->type_node, p->loc);
        check_type_size(s, p->type_node, p->name, p->loc);
        int offset = alloc_slot(s, p->type_node->kind == TYPE_NODE_ARRAY ||
                                   find_field_def(s, ptype)
                                   ? type_param_slot_size(&s->types, p->type_node)
                                   : get_type_size(s, ptype));

        Symbol *sym = ARENA_NEW(s->arena, Symbol);
        sym->name         = p->name;
        sym->type_name    = ptype;
        sym->is_mutable   = is_mut;
        sym->stack_offset = offset;
        sym->is_param     = true;
        sym->is_update    = p->is_update;
        sym->array_type   = p->type_node->kind == TYPE_NODE_ARRAY
                            ? p->type_node : NULL;
        sym->input_flag_offset = &p->input_flag_offset;
        sym->def_loc      = p->loc;
        scope_define(s, sym, p->loc);
        p->stack_offset = offset;

        /* update params need extra slot for caller address */
        if (p->is_update)
            p->wb_offset = alloc_slot(s, 8);
    }

    /* Body */
    check_block_dead_code(s, func->body, func->body_count);
    for (int i = 0; i < func->body_count; i++)
        analyze_stmt(s, func->body[i]);

    /* Return-path completeness: non-void functions must return on all paths */
    if (func->return_type &&
        !block_always_leaves(func->body, func->body_count, false))
    {
        sem_error(s, func->loc,
                  "not all code paths in function '%s' return a value",
                  func->name);
    }

    func->stack_size = align_up(s->stack_offset, 16);
    exit_scope(s);
    s->current_func = NULL;
}

/* ═════════════════════════════════════════════════════════════
 * Public API
 * ═════════════════════════════════════════════════════════════ */

void semantic_init(Semantic *s, Arena *arena)
{
    memset(s, 0, sizeof(*s));
    s->arena = arena;
}

/* Back to file level after an error unwound out of nested scopes */
static void reset_context(Semantic *s)
{
    undo_casts(s, 0);
    s->current_scope   = s->global_scope;
    s->loop_depth      = 0;
    s->flag_count      = 0;
    s->in_vardecl_init = false;
}

/* ── Field definitions ────────────────────────────────────── */

typedef struct {
    ASTFieldDef *defs;
    int          count, cap;
} FieldDefVec;

static void push_field_def(Semantic *s, FieldDefVec *v, ASTFieldDef def)
{
    if (v->count == v->cap) {
        int cap = v->cap ? v->cap * 2 : 16;
        ASTFieldDef *d = arena_alloc(s->arena, (size_t)cap * sizeof(ASTFieldDef));
        if (v->count > 0)
            memcpy(d, v->defs, (size_t)v->count * sizeof(ASTFieldDef));
        v->defs = d;
        v->cap  = cap;
    }
    v->defs[v->count++] = def;
}

/* Turn anonymous inline fields into named types ("Game.home"), so that the
 * rest of the compiler only has to deal with one kind of nested field. */
static void name_inline_fields(Semantic *s, FieldDefVec *out, ASTFieldDef def)
{
    for (int i = 0; i < def.member_count; i++) {
        ASTFieldMember *m = &def.members[i];
        if (m->inline_count == 0) continue;

        size_t len  = strlen(def.name) + strlen(m->name) + 2;
        char  *name = arena_alloc(s->arena, len);
        snprintf(name, len, "%s.%s", def.name, m->name);

        ASTTypeNode *node = m->type_node->kind == TYPE_NODE_ARRAY
                            ? m->type_node->array.elem : m->type_node;
        node->simple.name = name;

        ASTFieldDef sub = def;
        sub.name         = name;
        sub.members      = m->inline_members;
        sub.member_count = m->inline_count;
        sub.is_const     = def.is_const || m->is_const;
        sub.loc          = m->loc;
        name_inline_fields(s, out, sub);
    }
    push_field_def(s, out, def);
}

/* A field that contains itself would be infinitely large. */
static void check_field_cycle(Semantic *s, const ASTFieldDef *fd, int depth,
                              const ASTFieldDef *origin)
{
    if (depth > s->types.field_count)
        sem_error(s, origin->loc, "Field '%s' contains itself", origin->name);
    for (int i = 0; i < fd->member_count; i++) {
        const ASTTypeNode *n = fd->members[i].type_node;
        while (n->kind == TYPE_NODE_ARRAY) n = n->array.elem;
        ASTFieldDef *sub = find_field_def(s, n->simple.name);
        if (sub) check_field_cycle(s, sub, depth + 1, origin);
    }
}

static void collect_definitions(Semantic *s, ASTProgram *prog)
{
    /* Pass 0a – field definitions */
    FieldDefVec defs = {0};
    for (int i = 0; i < prog->field_count; i++)
        name_inline_fields(s, &defs, prog->field_defs[i]);
    prog->field_defs  = defs.defs;
    prog->field_count = defs.count;
    s->types = (TypeEnv){ prog->field_defs, prog->field_count,
                          prog->enum_defs, prog->enum_count };

    for (int i = 0; i < prog->field_count; i++) {
        s->file = prog->field_defs[i].file;
        for (int j = 0; j < i; j++) {
            if (strcmp(prog->field_defs[i].name,
                       prog->field_defs[j].name) == 0)
                sem_error(s, prog->field_defs[i].loc,
                          "Duplicate field type: %s", prog->field_defs[i].name);
        }
    }

    /* Pass 0b – enum definitions */
    for (int i = 0; i < prog->enum_count; i++) {
        s->file = prog->enum_defs[i].file;
        for (int j = 0; j < i; j++) {
            if (strcmp(prog->enum_defs[i].name,
                       prog->enum_defs[j].name) == 0)
                sem_error(s, prog->enum_defs[i].loc,
                          "Duplicate enum type: %s", prog->enum_defs[i].name);
        }
        if (find_field_def(s, prog->enum_defs[i].name))
            sem_error(s, prog->enum_defs[i].loc,
                      "Enum name conflicts with field type: %s",
                      prog->enum_defs[i].name);
        if (!is_integer_type(prog->enum_defs[i].underlying_type))
            sem_error(s, prog->enum_defs[i].loc,
                      "Enum '%s' needs an integer type, got '%s'",
                      prog->enum_defs[i].name,
                      prog->enum_defs[i].underlying_type);
        for (int v = 0; v < prog->enum_defs[i].variant_count; v++) {
            const ASTEnumVariant *variant = &prog->enum_defs[i].variants[v];
            if (!number_fits(s, variant->value, prog->enum_defs[i].underlying_type))
                sem_error(s, variant->loc, "Value of '%s.%s' does not fit into '%s'",
                          prog->enum_defs[i].name, variant->name,
                          prog->enum_defs[i].underlying_type);
        }
    }

    /* Member types and defaults may refer to any field or enum */
    for (int i = 0; i < prog->field_count; i++) {
        ASTFieldDef *fd = &prog->field_defs[i];
        s->file = fd->file;
        for (int m = 0; m < fd->member_count; m++)
            check_type_node(s, fd->members[m].type_node, fd->members[m].loc);
    }
    for (int i = 0; i < prog->field_count; i++) {
        s->file = prog->field_defs[i].file;
        check_field_cycle(s, &prog->field_defs[i], 0, &prog->field_defs[i]);
    }
}

/* Pass 1 – function signatures */
static void collect_functions(Semantic *s, ASTProgram *prog)
{
    for (int i = 0; i < prog->func_count; i++) {
        ASTFunction *fn = &prog->functions[i];
        s->file = fn->file;
        if (find_func_sig(s, fn->name))
            sem_error(s, fn->loc, "Duplicate function: %s", fn->name);

        FuncSig *fs = ARENA_NEW(s->arena, FuncSig);
        fs->name        = fn->name;
        fs->params      = fn->params;
        fs->param_count = fn->param_count;
        fs->return_type = fn->return_type
                          ? type_name_of_node(fn->return_type) : NULL;
        /* Treat explicit "void" the same as omitted return type */
        if (fs->return_type && strcmp(fs->return_type, "void") == 0)
            fs->return_type = NULL;
        if (prog->mode == MODE_COMPILE && strcmp(fn->name, "main") == 0) {
            if (fn->param_count > 0)
                sem_error(s, fn->loc, "'main' cannot have parameters");
            if (fs->return_type && strcmp(fs->return_type, "str") == 0)
                sem_error(s, fn->loc, "'main' must return an integer");
        }
        if (fs->return_type) {
            check_type_node(s, fn->return_type, fn->loc);
            if (!is_scalar_type(fs->return_type) &&
                !find_enum_def(s, fs->return_type))
                sem_error(s, fn->loc,
                          "Function '%s' cannot return an array or field; "
                          "use an 'update' parameter instead", fn->name);
        }
        fs->next       = s->func_sigs;
        s->func_sigs   = fs;
    }
}

/* Pass 1b – default values of members, they can call functions */
static void analyze_member_defaults(Semantic *s, ASTProgram *prog)
{
    for (int i = 0; i < prog->field_count; i++) {
        ASTFieldDef *fd = &prog->field_defs[i];
        s->file = fd->file;
        for (int m = 0; m < fd->member_count; m++) {
            ASTFieldMember *mem = &fd->members[m];
            check_type_size(s, mem->type_node, mem->name, mem->loc);
            if (!mem->default_value) continue;
            char what[160];
            snprintf(what, sizeof(what), "Default of '%s.%s'",
                     fd->name, mem->name);
            analyze_init(s, mem->default_value, mem->type_node, what, mem->loc);
        }
    }
}

int semantic_analyze(Semantic *s, ASTProgram *prog)
{
    s->global_scope  = new_scope(s, NULL);
    s->current_scope = s->global_scope;

    /* Errors in the definitions leave nothing sensible to check further */
    if (s->check_mode && setjmp(s->err_jmp))
        return s->error_count;

    collect_definitions(s, prog);
    collect_functions(s, prog);
    analyze_member_defaults(s, prog);

    /* Pass 2 – analyse function bodies */
    for (volatile int i = 0; i < prog->func_count; i++) {
        if (s->check_mode && setjmp(s->err_jmp)) {
            /* Recovery: skip this function, continue with next */
            reset_context(s);
            continue;
        }
        analyze_function(s, &prog->functions[i]);
    }

    /* Pass 3 – top-level statements */
    if (prog->stmt_count > 0) {
        s->current_func = NULL;
        s->file         = prog->file;
        s->stack_offset = 0;
        for (volatile int i = 0; i < prog->stmt_count; i++) {
            if (s->check_mode && setjmp(s->err_jmp)) {
                reset_context(s);
                define_wrong_variable(s, prog->statements[i]);
                continue;
            }
            analyze_stmt(s, prog->statements[i]);
            s->cast_count = 0;      /* from here on, the new types are valid */
        }
        prog->top_stack_size = align_up(s->stack_offset, 16);
    }

    return s->error_count;
}
