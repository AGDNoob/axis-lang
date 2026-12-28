/*
 * irgen.c – AST → three-address-code IR lowering for AXIS.
 *
 * Each expression produces a virtual-register (temp) result.
 * Statements emit loads/stores and control-flow instructions.
 * Logical AND/OR are lowered to short-circuit jumps here.
 */

#include "axis_ir.h"
#include "axis_types.h"
#include "axis_error.h"
#include <stdarg.h>
#include <inttypes.h>

/* ═════════════════════════════════════════════════════════════
 * Internal generator state
 * ═════════════════════════════════════════════════════════════ */

typedef struct IRScope IRScope;
typedef struct IRLocal IRLocal;

/* What a variable was before 'update name as type' */
typedef struct {
    IRLocal    *local;
    const char *type;
    int         stack_off;
} IRMove;

/* Where stop and skip go to */
typedef struct {
    const char     *flag;       /* NULL without @flag */
    int             brk, cont;  /* label ids */
    const CastJoin *joins;      /* types of all rounds of the loop */
    IRScope        *scope;      /* the one around the loop */
} IRLoop;

typedef struct {
    IRProgram    *prog;
    IRFunc       *cur;          /* function currently being lowered */
    const ASTFunction *cur_ast;
    IRLocal     **params;       /* where its parameters are now */
    Arena        *arena;
    const SourceFile *file;     /* of the current function (for diagnostics) */

    /* For resolving types → sizes we keep the semantic data around. */
    TypeEnv       types;

    /* The loops around the current statement, the innermost one last */
    IRLoop       *loops;
    int           loop_count, loop_cap;

    /* All type changes up to here, the oldest one first */
    IRMove       *moves;
    int           move_count, move_cap;
} IRGen;

/* ── Forward declarations ─────────────────────────────────── */
static IROper gen_expr(IRGen *g, ASTExpr *e);
static void   gen_stmt(IRGen *g, ASTStmt *st);

/* ═════════════════════════════════════════════════════════════
 * Helpers
 * ═════════════════════════════════════════════════════════════ */

static _Noreturn void ir_error(IRGen *g, SrcLoc loc,
                               const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    diag_reportv(DIAG_ERROR, g->file->path, g->file->text, loc.line, loc.col,
                 fmt, ap);
    va_end(ap);
    exit(1);
}

/* ── Operand constructors ─────────────────────────────────── */

static IROper oper_none(void)
{
    IROper o;
    memset(&o, 0, sizeof(o));
    o.kind = OPER_NONE;
    return o;
}

static IROper oper_temp(int id, int size)
{
    IROper o;
    memset(&o, 0, sizeof(o));
    o.kind    = OPER_TEMP;
    o.temp_id = id;
    o.size    = size;
    return o;
}

static IROper oper_imm(int64_t val, int size)
{
    IROper o;
    memset(&o, 0, sizeof(o));
    o.kind = OPER_IMM;
    o.imm  = val;
    o.size = size;
    return o;
}

static IROper oper_stack(int off, int size)
{
    IROper o;
    memset(&o, 0, sizeof(o));
    o.kind      = OPER_STACK;
    o.stack_off = off;
    o.size      = size;
    return o;
}

static IROper oper_label(int id)
{
    IROper o;
    memset(&o, 0, sizeof(o));
    o.kind     = OPER_LABEL;
    o.label_id = id;
    return o;
}

static IROper oper_func(const char *name)
{
    IROper o;
    memset(&o, 0, sizeof(o));
    o.kind      = OPER_FUNC;
    o.func_name = name;
    return o;
}

static IROper oper_str(int idx)
{
    IROper o;
    memset(&o, 0, sizeof(o));
    o.kind    = OPER_STR;
    o.str_idx = idx;
    o.size    = 8;
    return o;
}

/* ── New temporaries / labels ─────────────────────────────── */

static int new_temp(IRGen *g, int size)
{
    AXIS_UNUSED(size);
    return g->cur->temp_count++;
}

static int new_label(IRGen *g)
{
    static int label_counter = 0;
    AXIS_UNUSED(g);
    return label_counter++;
}

/* ── Emit instruction ─────────────────────────────────────── */

static IRInstr *emit(IRGen *g, IROpcode op, IROper dest, IROper src1,
                     IROper src2, int extra, SrcLoc loc)
{
    IRFunc *f = g->cur;
    if (f->instr_count >= f->instr_cap) {
        int newcap = f->instr_cap < 64 ? 64 : f->instr_cap * 2;
        IRInstr *ni = arena_alloc(g->arena, (size_t)newcap * sizeof(IRInstr));
        if (f->instr_count > 0)
            memcpy(ni, f->instrs, (size_t)f->instr_count * sizeof(IRInstr));
        f->instrs   = ni;
        f->instr_cap = newcap;
    }
    IRInstr *ins = &f->instrs[f->instr_count++];
    ins->op    = op;
    ins->dest  = dest;
    ins->src1  = src1;
    ins->src2  = src2;
    ins->extra = extra;
    ins->scale = 0;
    ins->disp  = 0;
    ins->loc   = loc;
    return ins;
}

#define EMIT(op, d, s1, s2)  emit(g, (op), (d), (s1), (s2), 0, e->loc)

/* ═════════════════════════════════════════════════════════════
 * Name → stack-offset tracking (simple lexical scope for IR)
 * Defined here so expression generators can call irgen_name_lookup.
 * ═════════════════════════════════════════════════════════════ */

struct IRLocal {
    const char *name;
    const char *type;
    int         stack_off;
    IRLocal    *next;
};

struct IRScope {
    IRScope *parent;
    IRLocal *locals;
};

static IRScope *s_scope = NULL;

static IRScope *irgen_scope_push(IRGen *g)
{
    IRScope *sc = ARENA_NEW(g->arena, IRScope);
    sc->parent = s_scope;
    sc->locals = NULL;
    s_scope = sc;
    return sc;
}

static void irgen_scope_pop(IRGen *g)
{
    AXIS_UNUSED(g);
    assert(s_scope);
    s_scope = s_scope->parent;
}

static IRLocal *irgen_scope_add(IRGen *g, const char *name, const char *type,
                                int stack_off)
{
    IRLocal *l = ARENA_NEW(g->arena, IRLocal);
    l->name      = name;
    l->type      = type;
    l->stack_off = stack_off;
    l->next      = s_scope->locals;
    s_scope->locals = l;
    return l;
}

static int irgen_name_lookup(IRGen *g, const char *name, SrcLoc loc)
{
    for (IRScope *sc = s_scope; sc; sc = sc->parent)
        for (IRLocal *l = sc->locals; l; l = l->next)
            if (strcmp(l->name, name) == 0)
                return l->stack_off;
    ir_error(g, loc, "Undefined variable '%s'", name);
}

/* The entry of a variable that is visible in this scope */
static IRLocal *irgen_find_local(IRScope *sc, const char *name)
{
    for (; sc; sc = sc->parent)
        for (IRLocal *l = sc->locals; l; l = l->next)
            if (strcmp(l->name, name) == 0)
                return l;
    assert(!"the semantic pass has found this variable");
    return NULL;
}

/* ── String table ─────────────────────────────────────────── */

/* The slot with the index of the text, or the free one where it belongs */
static int *find_string(const IRProgram *p, const char *str)
{
    uint32_t mask = (uint32_t)p->str_cap * 2 - 1;
    uint32_t i = ir_hash_text(str) & mask;
    while (p->str_slots[i] >= 0 && strcmp(p->strings[p->str_slots[i]], str) != 0)
        i = (i + 1) & mask;
    return &p->str_slots[i];
}

static int intern_string(IRGen *g, const char *str)
{
    IRProgram *p = g->prog;
    if (p->str_count >= p->str_cap) {
        int nc = p->str_cap < 16 ? 16 : p->str_cap * 2;
        const char **ns = arena_alloc(g->arena, (size_t)nc * sizeof(char*));
        if (p->str_count > 0)
            memcpy(ns, p->strings, (size_t)p->str_count * sizeof(char*));
        p->strings   = ns;
        p->str_cap   = nc;
        p->str_slots = arena_alloc(g->arena, (size_t)nc * 2 * sizeof(int));
        memset(p->str_slots, -1, (size_t)nc * 2 * sizeof(int));
        for (int i = 0; i < p->str_count; i++)
            *find_string(p, p->strings[i]) = i;
    }

    int *slot = find_string(p, str);
    if (*slot < 0) {
        p->strings[p->str_count] = str;
        *slot = p->str_count++;
    }
    return *slot;
}

/* ── Type helpers ─────────────────────────────────────────── */

static const char *expr_type(const ASTExpr *e)
{
    return e->inferred_type ? e->inferred_type : "i32";
}

static bool is_unsigned(IRGen *g, const char *t)
{
    return type_is_unsigned(&g->types, t);
}

static bool is_str(const char *t)
{
    return strcmp(t, "str") == 0;
}

/* Arrays and fields: handled by address, never held in a temp */
static bool is_aggregate(IRGen *g, const char *t)
{
    return strcmp(t, "array") == 0 || type_find_field(&g->types, t) != NULL;
}

/* The full type of an expression */
static ASTTypeNode *expr_type_node(IRGen *g, const ASTExpr *e)
{
    if (e->type_node) return e->type_node;
    ASTTypeNode *n = ARENA_NEW(g->arena, ASTTypeNode);
    n->kind        = TYPE_NODE_SIMPLE;
    n->loc         = e->loc;
    n->simple.name = expr_type(e);
    return n;
}

/* Reserve a hidden variable in the current frame */
static int alloc_hidden(IRGen *g, int size)
{
    g->cur->stack_size = AXIS_ALIGN(g->cur->stack_size, 8) + AXIS_ALIGN(size, 8);
    ir_add_object(g->cur, -g->cur->stack_size, size);
    return -g->cur->stack_size;
}

/* Remember a variable, and the slot for a failed input() if it has one */
static void add_variable(IRGen *g, int offset, int size, int flag_offset)
{
    ir_add_object(g->cur, offset, size);
    if (flag_offset) ir_add_object(g->cur, flag_offset, 1);
}

/* ═════════════════════════════════════════════════════════════
 * Values
 *
 * Integer temps follow one rule: the low 32 bits of a 1- or 2-byte value are
 * always extended according to its type.  Loads do that by themselves; results
 * of arithmetic, which the CPU does in 32 bits, go through narrow().
 * ═════════════════════════════════════════════════════════════ */

static IROper gen_const(IRGen *g, int64_t value, int size, bool uns, SrcLoc loc)
{
    int t = new_temp(g, size);
    emit(g, IR_LOAD_IMM, oper_temp(t, size), oper_imm(ir_canon(value, size, uns), size),
         oper_none(), 0, loc);
    return oper_temp(t, size);
}

/* The value of a variable or member in a slot of its own */
static IROper load_slot(IRGen *g, int off, int size, bool uns, SrcLoc loc)
{
    int t = new_temp(g, size);
    emit(g, IR_LOAD_VAR, oper_temp(t, size), oper_stack(off, size),
         oper_none(), uns ? 1 : 0, loc);
    return oper_temp(t, size);
}

/* Could evaluating e assign to a variable?  Only 'update' arguments can. */
static bool may_assign(const ASTExpr *e)
{
    if (!e) return false;
    switch (e->kind) {
    case EXPR_BINARY:
        return may_assign(e->binary.left) || may_assign(e->binary.right);
    case EXPR_UNARY:        return may_assign(e->unary.operand);
    case EXPR_INDEX:
        return may_assign(e->index.array) || may_assign(e->index.index);
    case EXPR_FIELD_ACCESS: return may_assign(e->field_access.object);
    case EXPR_COPY:         return may_assign(e->copy.expr);
    case EXPR_COPY_CAST:    return may_assign(e->copy_cast.expr);
    case EXPR_ARRAY_LIT:
        for (int i = 0; i < e->array_lit.count; i++)
            if (may_assign(e->array_lit.elements[i])) return true;
        return false;
    case EXPR_CALL:
        for (int i = 0; i < e->call.arg_count; i++)
            if ((e->call.update_flags && e->call.update_flags[i]) ||
                may_assign(e->call.args[i]))
                return true;
        return false;
    default:
        return false;
    }
}

/* Is e a number that is written in the source? */
static bool const_int(const ASTExpr *e, int64_t *v)
{
    if (e->kind == EXPR_INT_LIT) { *v = e->int_lit.value; return true; }
    if (e->kind == EXPR_UNARY && e->unary.op == TOK_MINUS &&
        e->unary.operand->kind == EXPR_INT_LIT) {
        *v = (int64_t)(0 - (uint64_t)e->unary.operand->int_lit.value);
        return true;
    }
    return false;
}

static IROper gen_binary_op(IRGen *g, IROpcode op, IROper a, IROper b,
                            int size, bool uns, SrcLoc loc)
{
    bool is_cmp = op >= IR_CMP_EQ && op <= IR_CMP_GE;
    int  dst_sz = is_cmp ? 1 : AXIS_MAX(size, 4);
    int64_t r;
    if (a.kind == OPER_IMM && b.kind == OPER_IMM &&
        ir_fold_binary(op, a.imm, b.imm, size, uns, &r))
        return oper_imm(r, dst_sz);

    bool sign_matters = op == IR_DIV || op == IR_MOD || op == IR_SHR ||
                        (op >= IR_CMP_LT && op <= IR_CMP_GE);
    int t = new_temp(g, dst_sz);
    emit(g, op, oper_temp(t, dst_sz), a, b, uns && sign_matters ? 1 : 0, loc);
    return oper_temp(t, dst_sz);
}

/* Bring a 32-bit result back into the range of a 1- or 2-byte type */
static IROper narrow(IRGen *g, IROper v, int size, bool uns, SrcLoc loc)
{
    if (size >= 4) return v;
    if (v.kind == OPER_IMM) return oper_imm(ir_canon(v.imm, size, uns), size);
    int t = new_temp(g, size);
    emit(g, uns ? IR_ZEXT : IR_SEXT, oper_temp(t, size), v, oper_none(),
         size, loc);
    return oper_temp(t, size);
}

/* Arithmetic on two values of the same integer type */
static IROper gen_arith(IRGen *g, IROpcode op, IROper a, IROper b,
                        int size, bool uns, SrcLoc loc)
{
    IROper r = gen_binary_op(g, op, a, b, size, uns, loc);
    bool can_overflow = op == IR_ADD || op == IR_SUB || op == IR_MUL ||
                        op == IR_SHL || (op == IR_DIV && !uns);
    if (size < 4 && !can_overflow) { r.size = size; return r; }
    return narrow(g, r, size, uns, loc);
}

/* Convert between integer types */
static IROper convert(IRGen *g, IROper v, int from, bool from_uns,
                      int to, bool to_uns, SrcLoc loc)
{
    if (from == to && (from_uns == to_uns || to >= 4)) return v;
    if (v.kind == OPER_IMM)
        return oper_imm(ir_canon(ir_extend(v.imm, from, from_uns), to, to_uns), to);

    if (to < 4) {
        if (from == 8) {
            int lo = new_temp(g, 4);
            emit(g, IR_TRUNC, oper_temp(lo, 4), v, oper_none(), 0, loc);
            v = oper_temp(lo, 4);
        }
        return narrow(g, v, to, to_uns, loc);
    }
    int t = new_temp(g, to);
    if (to < from)
        emit(g, IR_TRUNC, oper_temp(t, to), v, oper_none(), 0, loc);
    else
        emit(g, from_uns ? IR_ZEXT : IR_SEXT, oper_temp(t, to), v, oper_none(),
             from, loc);
    return oper_temp(t, to);
}

/* ═════════════════════════════════════════════════════════════
 * Addresses
 * ═════════════════════════════════════════════════════════════ */

/* A place in memory: base + index * scale + off */
typedef struct {
    IROper base;        /* a slot of the frame, or a pointer in a temp; with an
                         * index, its size says how long the array is */
    IROper index;       /* OPER_NONE for a place that is known */
    int    scale;       /* 1, 2, 4 or 8 */
    int    off;
} Place;

static Place gen_place(IRGen *g, ASTExpr *e);
static void  gen_store(IRGen *g, Place dst, ASTTypeNode *type, ASTExpr *v,
                       SrcLoc loc);

static Place stack_place(int off)
{
    return (Place){ .base = oper_stack(off, 8) };
}

/* The offset stays apart from the base of an indexed array, whose start and
 * end the optimizer has to know. */
static Place place_at(Place p, int off)
{
    if (p.base.kind == OPER_STACK && p.index.kind == OPER_NONE)
        p.base.stack_off += off;
    else
        p.off += off;
    return p;
}

/* The address of size bytes as a pointer value */
static IROper place_ptr(IRGen *g, Place p, int size, SrcLoc loc)
{
    if (p.base.kind == OPER_TEMP && p.index.kind == OPER_NONE && p.off == 0)
        return p.base;
    int extent = p.index.kind == OPER_NONE ? size : p.base.size;
    p.base.size = 8;
    IROper t = oper_temp(new_temp(g, 8), 8);
    IRInstr *lea = emit(g, IR_LEA, t, p.base, p.index, extent, loc);
    lea->scale = p.scale;
    lea->disp  = p.off;
    return t;
}

/* Part of the address of a valid element: the result is in range */
static IROper gen_index_op(IRGen *g, IROpcode op, IROper a, IROper b, SrcLoc loc)
{
    IROper t = oper_temp(new_temp(g, 4), 4);
    emit(g, op, t, a, b, IR_IN_RANGE, loc);
    return t;
}

static IROper scale_index(IRGen *g, IROper index, int factor, SrcLoc loc)
{
    if (factor == 1) return index;
    return gen_index_op(g, IR_MUL, index, oper_imm(factor, 4), loc);
}

/* The index of a valid element in 32 bits, arrays are small enough for that */
static IROper narrow_index(IRGen *g, IROper index, SrcLoc loc)
{
    if (index.size != 8) return index;
    if (index.kind == OPER_IMM) return oper_imm(ir_canon(index.imm, 4, false), 4);
    IROper low = oper_temp(new_temp(g, 4), 4);
    emit(g, IR_TRUNC, low, index, oper_none(), 0, loc);
    return low;
}

/* An element of the array with 'count' elements at arr.  The CPU multiplies
 * the index by up to 8, the rest of the element size is done before. */
static Place element_place(IRGen *g, Place arr, IROper index, int elem_size,
                           int count, SrcLoc loc)
{
    if (index.kind == OPER_IMM && index.imm >= 0 && index.imm < count)
        return place_at(arr, (int)index.imm * elem_size);

    int scale = 1;
    while (scale < 8 && elem_size % (scale * 2) == 0) scale *= 2;
    int factor = elem_size / scale;

    bool nested = arr.index.kind != OPER_NONE;
    if (factor > 1 || nested) index = narrow_index(g, index, loc);

    Place p = arr;
    if (nested) {
        /* An array in an element: two indexes become one */
        p.scale = AXIS_MIN(arr.scale, scale);
        IROper outer = scale_index(g, narrow_index(g, arr.index, loc),
                                   arr.scale / p.scale, loc);
        index = scale_index(g, index, elem_size / p.scale, loc);
        p.index = gen_index_op(g, IR_ADD, outer, index, loc);
    } else {
        p.scale = scale;
        p.index = scale_index(g, index, factor, loc);
        if (p.base.kind == OPER_STACK) p.base.size = count * elem_size;
    }
    return p;
}

static int member_offset(IRGen *g, const ASTExpr *object, const char *member)
{
    ASTFieldDef *fd = type_find_field(&g->types, expr_type(object));
    ASTFieldMember *m = fd ? type_find_member(fd, member) : NULL;
    if (!m) ir_error(g, object->loc, "Unknown member '%s'", member);
    return type_member_offset(&g->types, fd, m);
}

/* Evaluate the index of an element.  A constant that is in range stays one. */
static IROper gen_index(IRGen *g, const ASTExpr *e)
{
    int64_t v;
    if (const_int(e->index.index, &v) && v >= 0 &&
        v < e->index.array->type_node->array.size)
        return oper_imm(v, 4);
    return gen_expr(g, e->index.index);
}

static Place index_place(IRGen *g, Place arr, const ASTExpr *e, IROper index)
{
    const ASTTypeNode *type = e->index.array->type_node;
    return element_place(g, arr, index, type_node_size(&g->types, type->array.elem),
                         type->array.size, e->loc);
}

/* Where an array or field lives */
static Place gen_place(IRGen *g, ASTExpr *e)
{
    switch (e->kind) {
    case EXPR_IDENT:
        return stack_place(irgen_name_lookup(g, e->ident.name, e->loc));
    case EXPR_COPY:
        return gen_place(g, e->copy.expr);
    case EXPR_FIELD_ACCESS:
        return place_at(gen_place(g, e->field_access.object),
                        member_offset(g, e->field_access.object,
                                      e->field_access.member));
    case EXPR_INDEX: {
        Place  arr   = gen_place(g, e->index.array);
        IROper index = gen_index(g, e);
        return index_place(g, arr, e, index);
    }
    default: {
        /* A literal or constructor without a variable of its own */
        ASTTypeNode *type = expr_type_node(g, e);
        Place p = stack_place(alloc_hidden(g, type_node_size(&g->types, type)));
        gen_store(g, p, type, e, e->loc);
        return p;
    }
    }
}

static void emit_copy(IRGen *g, Place dst, Place src, int size, bool is_inline,
                      SrcLoc loc)
{
    IROper s = place_ptr(g, src, size, loc);
    IROper d = place_ptr(g, dst, size, loc);
    emit(g, IR_MEMCPY, d, s, oper_imm(size, 4), is_inline ? 1 : 0, loc);
}

static IROper load_scalar(IRGen *g, Place src, int size, bool uns, SrcLoc loc)
{
    if (src.index.kind == OPER_NONE && src.base.kind == OPER_STACK)
        return load_slot(g, src.base.stack_off, size, uns, loc);

    IROper t = oper_temp(new_temp(g, size), size);
    int extra = size | (uns ? 0x100 : 0);
    if (src.index.kind == OPER_NONE) {
        emit(g, IR_FIELD_LOAD, t, src.base, oper_imm(src.off, 4), extra, loc);
        return t;
    }
    IRInstr *load = emit(g, IR_INDEX_LOAD, t, src.base, src.index, extra, loc);
    load->scale = src.scale;
    load->disp  = src.off;
    return t;
}

static void store_scalar(IRGen *g, Place dst, IROper v, int size, SrcLoc loc)
{
    if (dst.index.kind != OPER_NONE) {
        IRInstr *store = emit(g, IR_INDEX_STORE, dst.base, dst.index, v, size, loc);
        store->scale = dst.scale;
        store->disp  = dst.off;
    } else if (dst.base.kind == OPER_STACK) {
        emit(g, IR_STORE_VAR, oper_stack(dst.base.stack_off, size), v,
             oper_none(), 0, loc);
    } else {
        emit(g, IR_FIELD_STORE, dst.base, oper_imm(dst.off, 4), v, size, loc);
    }
}

/* ═════════════════════════════════════════════════════════════
 * Initialisation
 *
 * A declaration without a value gets the defaults of its type: zero, "", the
 * first variant of an enum and the member defaults of a field.
 * ═════════════════════════════════════════════════════════════ */

static bool default_is_zero(IRGen *g, const ASTTypeNode *type)
{
    if (type->kind == TYPE_NODE_ARRAY)
        return default_is_zero(g, type->array.elem);
    if (is_str(type->simple.name)) return false;
    ASTEnumDef *ed = type_find_enum(&g->types, type->simple.name);
    if (ed) return ed->variant_count == 0 || ed->variants[0].value == 0;
    ASTFieldDef *fd = type_find_field(&g->types, type->simple.name);
    for (int i = 0; fd && i < fd->member_count; i++) {
        const ASTExpr *dv = fd->members[i].default_value;
        bool zero = dv ? (dv->kind == EXPR_INT_LIT  && dv->int_lit.value == 0) ||
                         (dv->kind == EXPR_BOOL_LIT && !dv->bool_lit.value)
                       : default_is_zero(g, fd->members[i].type_node);
        if (!zero) return false;
    }
    return true;
}

static int count_scalars(IRGen *g, const ASTTypeNode *type)
{
    if (type->kind == TYPE_NODE_ARRAY)
        return type->array.size * count_scalars(g, type->array.elem);
    ASTFieldDef *fd = type_find_field(&g->types, type->simple.name);
    if (!fd) return 1;
    int n = 0;
    for (int i = 0; i < fd->member_count; i++)
        n += count_scalars(g, fd->members[i].type_node);
    return n;
}

static void gen_default(IRGen *g, Place dst, ASTTypeNode *type, SrcLoc loc)
{
    enum { MAX_UNROLLED = 16 };
    int size = type_node_size(&g->types, type);

    if (count_scalars(g, type) > MAX_UNROLLED && default_is_zero(g, type)) {
        emit(g, IR_MEMCPY, place_ptr(g, dst, size, loc), oper_imm(0, 8),
             oper_imm(size, 4), 0, loc);
        return;
    }

    if (type->kind == TYPE_NODE_ARRAY) {
        ASTTypeNode *elem = type->array.elem;
        int esz = type_node_size(&g->types, elem);
        int n   = type->array.size;
        if (count_scalars(g, type) > MAX_UNROLLED && n > 1) {
            /* Initialise the first element, then copy all finished elements
             * behind themselves until the array is full. */
            gen_default(g, dst, elem, loc);
            for (int done = 1; done < n; done *= 2)
                emit_copy(g, place_at(dst, done * esz), dst,
                          AXIS_MIN(done, n - done) * esz, false, loc);
            return;
        }
        for (int i = 0; i < n; i++)
            gen_default(g, place_at(dst, i * esz), elem, loc);
        return;
    }

    ASTFieldDef *fd = type_find_field(&g->types, type->simple.name);
    if (fd) {
        for (int i = 0; i < fd->member_count; i++) {
            ASTFieldMember *m = &fd->members[i];
            Place p = place_at(dst, type_member_offset(&g->types, fd, m));
            if (m->default_value)
                gen_store(g, p, m->type_node, m->default_value, loc);
            else
                gen_default(g, p, m->type_node, loc);
        }
        return;
    }

    IROper v;
    if (is_str(type->simple.name)) {
        int t = new_temp(g, 8);
        v = oper_temp(t, 8);
        emit(g, IR_LOAD_STR, v, oper_str(intern_string(g, "")), oper_none(),
             0, loc);
    } else {
        ASTEnumDef *ed = type_find_enum(&g->types, type->simple.name);
        v = gen_const(g, ed && ed->variant_count > 0 ?
                         (int64_t)ed->variants[0].value : 0,
                      size, is_unsigned(g, type->simple.name), loc);
    }
    store_scalar(g, dst, v, size, loc);
}

/* Is e a field constructor such as Point(1, 2)? */
static ASTFieldDef *constructed_field(IRGen *g, const ASTExpr *e)
{
    if (e->kind != EXPR_CALL || strcmp(e->call.name, expr_type(e)) != 0)
        return NULL;
    return type_find_field(&g->types, e->call.name);
}

/* Store the value of an expression of any type */
static void gen_store(IRGen *g, Place dst, ASTTypeNode *type, ASTExpr *v,
                      SrcLoc loc)
{
    if (v->kind == EXPR_ARRAY_LIT) {
        int esz = type_node_size(&g->types, type->array.elem);
        for (int i = 0; i < v->array_lit.count; i++)
            gen_store(g, place_at(dst, i * esz), type->array.elem,
                      v->array_lit.elements[i], loc);
        return;
    }

    ASTFieldDef *fd = constructed_field(g, v);
    if (fd) {
        for (int i = 0; i < fd->member_count; i++) {
            ASTFieldMember *m = &fd->members[i];
            Place p = place_at(dst, type_member_offset(&g->types, fd, m));
            if (i < v->call.arg_count)
                gen_store(g, p, m->type_node, v->call.args[i], loc);
            else if (m->default_value)
                gen_store(g, p, m->type_node, m->default_value, loc);
            else
                gen_default(g, p, m->type_node, loc);
        }
        return;
    }

    int size = type_node_size(&g->types, type);
    if (is_aggregate(g, expr_type(v))) {
        bool is_inline = v->kind == EXPR_COPY && v->copy.compile_time;
        emit_copy(g, dst, gen_place(g, v), size, is_inline, loc);
        return;
    }
    store_scalar(g, dst, gen_expr(g, v), size, loc);
}

/* ═════════════════════════════════════════════════════════════
 * Expression IR generation
 * ═════════════════════════════════════════════════════════════ */

static IROper gen_string_lit(IRGen *g, ASTExpr *e)
{
    int idx = intern_string(g, e->string_lit.value);
    int t   = new_temp(g, 8);
    EMIT(IR_LOAD_STR, oper_temp(t, 8), oper_str(idx), oper_none());
    return oper_temp(t, 8);
}

static IROper gen_ident(IRGen *g, ASTExpr *e)
{
    int  sz    = type_size_of(&g->types, expr_type(e));
    int  off   = irgen_name_lookup(g, e->ident.name, e->loc);
    return load_slot(g, off, sz, is_unsigned(g, expr_type(e)), e->loc);
}

/* Short-circuit 'and' / 'or' */
static IROper gen_logical(IRGen *g, ASTExpr *e)
{
    bool is_and    = e->binary.op == TOK_AND;
    int  short_lbl = new_label(g);
    int  end_lbl   = new_label(g);
    int  t         = new_temp(g, 1);

    IROper lv = gen_expr(g, e->binary.left);
    EMIT(is_and ? IR_JZ : IR_JNZ, oper_label(short_lbl), lv, oper_none());

    IROper rv = gen_expr(g, e->binary.right);
    EMIT(IR_MOV, oper_temp(t, 1), rv, oper_none());
    EMIT(IR_JMP, oper_label(end_lbl), oper_none(), oper_none());

    EMIT(IR_LABEL, oper_label(short_lbl), oper_none(), oper_none());
    EMIT(IR_LOAD_IMM, oper_temp(t, 1), oper_imm(is_and ? 0 : 1, 1), oper_none());
    EMIT(IR_LABEL, oper_label(end_lbl), oper_none(), oper_none());
    return oper_temp(t, 1);
}

/* Is a == b, or with 'ne', is a != b? */
static IROper gen_str_compare(IRGen *g, IROper a, IROper b, bool ne, SrcLoc loc)
{
    int t = new_temp(g, 1);
    emit(g, IR_STR_EQ, oper_temp(t, 1), a, b, ne ? 1 : 0, loc);
    return oper_temp(t, 1);
}

static IROpcode binary_opcode(IRGen *g, TokenType op, SrcLoc loc)
{
    switch (op) {
    case TOK_PLUS:    case TOK_PLUS_ASSIGN:    return IR_ADD;
    case TOK_MINUS:   case TOK_MINUS_ASSIGN:   return IR_SUB;
    case TOK_STAR:    case TOK_STAR_ASSIGN:    return IR_MUL;
    case TOK_SLASH:   case TOK_SLASH_ASSIGN:   return IR_DIV;
    case TOK_PERCENT: case TOK_PERCENT_ASSIGN: return IR_MOD;
    case TOK_AMP:     case TOK_AMP_ASSIGN:     return IR_BIT_AND;
    case TOK_PIPE:    case TOK_PIPE_ASSIGN:    return IR_BIT_OR;
    case TOK_CARET:   case TOK_CARET_ASSIGN:   return IR_BIT_XOR;
    case TOK_LSHIFT:  case TOK_LSHIFT_ASSIGN:  return IR_SHL;
    case TOK_RSHIFT:  case TOK_RSHIFT_ASSIGN:  return IR_SHR;
    case TOK_EQ:      return IR_CMP_EQ;
    case TOK_NE:      return IR_CMP_NE;
    case TOK_LT:      return IR_CMP_LT;
    case TOK_LE:      return IR_CMP_LE;
    case TOK_GT:      return IR_CMP_GT;
    case TOK_GE:      return IR_CMP_GE;
    default:
        ir_error(g, loc, "Unsupported binary operator");
    }
}

static IROper gen_binop(IRGen *g, ASTExpr *e)
{
    TokenType op = e->binary.op;
    if (op == TOK_AND || op == TOK_OR) return gen_logical(g, e);

    IROper lv = gen_expr(g, e->binary.left);
    IROper rv = gen_expr(g, e->binary.right);

    /* Both sides have the same type */
    const char *type = expr_type(e->binary.left);
    if (is_str(type)) {
        if (op == TOK_EQ || op == TOK_NE)
            return gen_str_compare(g, lv, rv, op == TOK_NE, e->loc);
        int t = new_temp(g, 8);
        EMIT(IR_STR_CONCAT, oper_temp(t, 8), lv, rv);
        return oper_temp(t, 8);
    }

    int      size = type_size_of(&g->types, type);
    bool     uns  = is_unsigned(g, type);
    IROpcode irop = binary_opcode(g, op, e->loc);
    if (irop >= IR_CMP_EQ && irop <= IR_CMP_GE)
        return gen_binary_op(g, irop, lv, rv, size, uns, e->loc);
    return gen_arith(g, irop, lv, rv, size, uns, e->loc);
}

static IROper gen_unary(IRGen *g, ASTExpr *e)
{
    IROper ov   = gen_expr(g, e->unary.operand);
    int    size = type_size_of(&g->types, expr_type(e));
    bool   neg  = e->unary.op == TOK_MINUS;
    int    dst  = neg ? AXIS_MAX(size, 4) : 1;

    IROper r;
    int64_t folded;
    if (ov.kind == OPER_IMM &&
        ir_fold_unary(neg ? IR_NEG : IR_LOG_NOT, ov.imm, ov.size, dst, &folded)) {
        r = oper_imm(folded, dst);
    } else {
        r = oper_temp(new_temp(g, dst), dst);
        EMIT(neg ? IR_NEG : IR_LOG_NOT, r, ov, oper_none());
    }
    return neg ? narrow(g, r, size, is_unsigned(g, expr_type(e)), e->loc) : r;
}

static IROper gen_call(IRGen *g, ASTExpr *e)
{
    int nargs = e->call.arg_count;

    /* 'update' parameters take a hidden argument: where to write back */
    int update_count = 0;
    for (int i = 0; i < nargs; i++)
        if (e->call.update_flags[i]) update_count++;
    int total_args = nargs + update_count;

    IROper *arg_vals = total_args > 0
        ? arena_alloc(g->arena, (size_t)total_args * sizeof(IROper))
        : NULL;

    /* Evaluate all arguments first, so that nested calls do not clobber the
     * argument registers of this one. */
    for (int i = 0; i < nargs; i++) {
        ASTExpr *arg = e->call.args[i];
        bool assigned_later = false;
        for (int j = i + 1; j < nargs; j++)
            assigned_later |= may_assign(e->call.args[j]);

        if (is_aggregate(g, expr_type(arg))) {
            /* Passed by address; the callee makes its own copy */
            Place src  = gen_place(g, arg);
            int   size = type_node_size(&g->types, expr_type_node(g, arg));
            if (assigned_later) {
                Place tmp = stack_place(alloc_hidden(g, size));
                emit_copy(g, tmp, src, size, false, e->loc);
                src = tmp;
            }
            arg_vals[i] = place_ptr(g, src, size, e->loc);
        } else {
            arg_vals[i] = gen_expr(g, arg);
        }
    }
    for (int i = 0, hidden = nargs; i < nargs; i++)
        if (e->call.update_flags[i])
            arg_vals[hidden++] = place_ptr(g, gen_place(g, e->call.args[i]),
                type_node_size(&g->types, expr_type_node(g, e->call.args[i])),
                e->loc);

    /* The back-end expects the IR_ARGs directly before their call */
    for (int i = 0; i < total_args; i++) {
        bool copied = i < nargs && is_aggregate(g, expr_type(e->call.args[i]));
        emit(g, IR_ARG, oper_imm(i, 4), arg_vals[i], oper_none(),
             copied ? IR_READ_ONLY : 0, e->loc);
    }

    int sz = type_size_of(&g->types, expr_type(e));
    int t  = new_temp(g, sz);
    emit(g, IR_CALL, oper_temp(t, sz), oper_func(e->call.name),
         oper_imm(total_args, 4), 0, e->loc);
    return oper_temp(t, sz);
}

/* Read an array element or a member */
static IROper gen_element_access(IRGen *g, ASTExpr *e)
{
    return load_scalar(g, gen_place(g, e), type_size_of(&g->types, expr_type(e)),
                       is_unsigned(g, expr_type(e)), e->loc);
}

static IROper gen_enum_access(IRGen *g, ASTExpr *e)
{
    ASTEnumDef *ed = type_find_enum(&g->types, e->enum_access.enum_name);
    if (!ed) ir_error(g, e->loc, "Unknown enum: %s", e->enum_access.enum_name);

    int64_t val = 0;
    for (int i = 0; i < ed->variant_count; i++)
        if (strcmp(ed->variants[i].name, e->enum_access.variant) == 0)
            val = (int64_t)ed->variants[i].value;

    return gen_const(g, val, type_size_of(&g->types, ed->name),
                     is_unsigned(g, ed->name), e->loc);
}

static IROper gen_copy_cast(IRGen *g, ASTExpr *e)
{
    const char *from = expr_type(e->copy_cast.expr);
    const char *to   = expr_type(e);
    IROper v = gen_expr(g, e->copy_cast.expr);
    return convert(g, v, type_size_of(&g->types, from), is_unsigned(g, from),
                   type_size_of(&g->types, to), is_unsigned(g, to), e->loc);
}

/* Read one line of input.  With flag_off != 0, remember in that slot whether
 * the line could not be used for the type. */
static IROper gen_input(IRGen *g, ASTExpr *e, int flag_off)
{
    if (e->input.prompt) {
        IROper v = gen_expr(g, e->input.prompt);
        emit(g, IR_WRITE, oper_imm(0, 4), v, oper_none(), 1, e->loc);
    }

    const char *type = expr_type(e);
    bool text = is_str(type);
    IROper line = oper_temp(new_temp(g, 8), 8);
    EMIT(IR_READ, line, oper_imm(text ? 1 : 0, 4), oper_none());

    IROper failed = oper_none();
    if (flag_off) {
        failed = oper_temp(new_temp(g, 1), 1);
        EMIT(IR_READ, failed, oper_imm(3, 4), oper_none());
    }

    IROper v = line;
    if (strcmp(type, "bool") == 0) {
        v = gen_binary_op(g, IR_CMP_NE, line, oper_imm(0, 8), 8, false, e->loc);
    } else if (!text) {
        int  sz  = type_size_of(&g->types, type);
        bool uns = is_unsigned(g, type);
        v = convert(g, line, 8, false, sz, uns, e->loc);
        if (flag_off && sz < 8) {
            /* A number that does not fit the type is not valid input */
            IROper back = convert(g, v, sz, uns, 8, false, e->loc);
            IROper ne   = gen_binary_op(g, IR_CMP_NE, back, line, 8, false,
                                        e->loc);
            IROper both = oper_temp(new_temp(g, 1), 1);
            EMIT(IR_BIT_OR, both, failed, ne);
            failed = both;
        }
    }
    if (flag_off)
        emit(g, IR_STORE_VAR, oper_stack(flag_off, 1), failed, oper_none(),
             0, e->loc);
    return v;
}

/* ── Expression dispatch ──────────────────────────────────── */

static IROper gen_expr(IRGen *g, ASTExpr *e)
{
    switch (e->kind) {
    case EXPR_INT_LIT:
        return gen_const(g, e->int_lit.value,
                         type_size_of(&g->types, expr_type(e)),
                         is_unsigned(g, expr_type(e)), e->loc);
    case EXPR_BOOL_LIT:     return gen_const(g, e->bool_lit.value, 1, true, e->loc);
    case EXPR_STRING_LIT:   return gen_string_lit(g, e);
    case EXPR_IDENT:        return gen_ident(g, e);
    case EXPR_BINARY:       return gen_binop(g, e);
    case EXPR_UNARY:        return gen_unary(g, e);
    case EXPR_CALL:         return gen_call(g, e);
    case EXPR_INDEX:
    case EXPR_FIELD_ACCESS: return gen_element_access(g, e);
    case EXPR_ENUM_ACCESS:  return gen_enum_access(g, e);
    case EXPR_COPY:         return gen_expr(g, e->copy.expr);
    case EXPR_COPY_CAST:    return gen_copy_cast(g, e);
    case EXPR_INPUT:        return gen_input(g, e, 0);
    case EXPR_INPUT_FAILED:
        return load_slot(g, e->input_failed.input_flag_offset, 1, true, e->loc);
    case EXPR_RANGE:
        ir_error(g, e->loc, "Range expression is only valid in a for-loop");
    case EXPR_ARRAY_LIT:
        ir_error(g, e->loc, "Array literal cannot be used here");
    }
    ir_error(g, e->loc, "Unsupported expression kind");
}

/* ═════════════════════════════════════════════════════════════
 * Statement IR generation
 * ═════════════════════════════════════════════════════════════ */

static void gen_block(IRGen *g, ASTStmt **body, int count)
{
    irgen_scope_push(g);
    for (int i = 0; i < count; i++)
        gen_stmt(g, body[i]);
    irgen_scope_pop(g);
}

static void emit_label(IRGen *g, int label, SrcLoc loc)
{
    emit(g, IR_LABEL, oper_label(label), oper_none(), oper_none(), 0, loc);
}

static void emit_jump(IRGen *g, int label, SrcLoc loc)
{
    emit(g, IR_JMP, oper_label(label), oper_none(), oper_none(), 0, loc);
}

static void emit_branch(IRGen *g, IROpcode op, int label, IROper cond, SrcLoc loc)
{
    emit(g, op, oper_label(label), cond, oper_none(), 0, loc);
}

static void gen_vardecl(IRGen *g, ASTStmt *st)
{
    Place        dst   = stack_place(st->var_decl.stack_offset);
    ASTTypeNode *type  = st->var_decl.type_node;
    ASTExpr     *value = st->var_decl.value;

    if (!st->var_decl.is_alias) {
        add_variable(g, st->var_decl.stack_offset, type_node_size(&g->types, type),
                     st->var_decl.input_flag_offset);
        if (value && value->kind == EXPR_INPUT)
            store_scalar(g, dst,
                         gen_input(g, value, st->var_decl.input_flag_offset),
                         type_node_size(&g->types, type), st->loc);
        else if (value)
            gen_store(g, dst, type, value, st->loc);
        else
            gen_default(g, dst, type, st->loc);
    }

    /* Not visible in its own initialiser */
    irgen_scope_add(g, st->var_decl.name, type_node_name(st->var_decl.type_node),
                    st->var_decl.stack_offset);
}

/* The constructor may read the old value, as in p = Point(p.y, p.x) */
static void gen_constructor_assign(IRGen *g, ASTExpr *target, ASTExpr *v,
                                   SrcLoc loc)
{
    Place src = gen_place(g, v);
    emit_copy(g, gen_place(g, target), src,
              type_size_of(&g->types, expr_type(v)), false, loc);
}

static void gen_assign(IRGen *g, ASTStmt *st)
{
    Place    dst = stack_place(irgen_name_lookup(g, st->assign.name, st->loc));
    ASTExpr *v   = st->assign.value;
    if (constructed_field(g, v)) {
        ASTExpr target = { .kind = EXPR_IDENT, .loc = st->loc };
        target.ident.name = st->assign.name;
        gen_constructor_assign(g, &target, v, st->loc);
        return;
    }
    if (v->kind == EXPR_INPUT)
        store_scalar(g, dst, gen_input(g, v, st->assign.input_flag_offset),
                     type_size_of(&g->types, expr_type(v)), st->loc);
    else
        gen_store(g, dst, expr_type_node(g, v), v, st->loc);
}

/* Assign to an array element or a member */
static void gen_element_assign(IRGen *g, ASTExpr *target, ASTExpr *value,
                               SrcLoc loc)
{
    const char *type = expr_type(target);
    if (constructed_field(g, value)) {
        gen_constructor_assign(g, target, value, loc);
        return;
    }
    if (is_aggregate(g, type)) {
        gen_store(g, gen_place(g, target), expr_type_node(g, target), value, loc);
        return;
    }

    IROper val = gen_expr(g, value);
    store_scalar(g, gen_place(g, target), val,
                 type_size_of(&g->types, type), loc);
}

static void gen_compound_assign(IRGen *g, ASTStmt *st)
{
    ASTExpr    *target = st->compound_assign.target;
    ASTExpr    *value  = st->compound_assign.value;
    const char *type   = expr_type(target);
    const char *vtype  = expr_type(value);
    int         sz     = type_size_of(&g->types, type);
    bool        uns    = is_unsigned(g, type);
    IROpcode    op     = binary_opcode(g, st->compound_assign.op, st->loc);

    /* Locate the target once, so that its index is evaluated only once */
    Place  place;
    IROper old;
    if (target->kind == EXPR_IDENT) {
        place = gen_place(g, target);
        old   = gen_ident(g, target);
    } else {
        place = gen_place(g, target);
        old   = load_scalar(g, place, sz, uns, st->loc);
    }

    IROper v = gen_expr(g, value);
    v = convert(g, v, type_size_of(&g->types, vtype), is_unsigned(g, vtype),
                sz, uns, st->loc);
    store_scalar(g, place, gen_arith(g, op, old, v, sz, uns, st->loc), sz, st->loc);
}

static void gen_write(IRGen *g, ASTStmt *st)
{
    const char *type = expr_type(st->write.value);
    int kind = is_str(type)              ? 1 :
               strcmp(type, "bool") == 0 ? 2 :
               is_unsigned(g, type)      ? 4 : 0;
    IROper v = gen_expr(g, st->write.value);
    emit(g, IR_WRITE, oper_imm(st->write.newline ? 1 : 0, 4),
         v, oper_none(), kind, st->loc);
}

/* ── Type changes by 'update name as type' ────────────────── */

/* The value of a variable, converted to another integer type */
static IROper load_as(IRGen *g, const IRLocal *l, const char *type, SrcLoc loc)
{
    int    size = type_size_of(&g->types, l->type);
    bool   uns  = is_unsigned(g, l->type);
    IROper v    = load_slot(g, l->stack_off, size, uns, loc);
    return convert(g, v, size, uns, type_size_of(&g->types, type),
                   is_unsigned(g, type), loc);
}

/* From here on, the variable is somewhere else, until undo_moves() */
static void move_local(IRGen *g, IRLocal *l, const char *type, int offset)
{
    if (g->move_count == g->move_cap) {
        int     cap = g->move_cap ? g->move_cap * 2 : 16;
        IRMove *m   = arena_alloc(g->arena, (size_t)cap * sizeof(IRMove));
        if (g->move_count > 0)
            memcpy(m, g->moves, (size_t)g->move_count * sizeof(IRMove));
        g->moves    = m;
        g->move_cap = cap;
    }
    g->moves[g->move_count++] = (IRMove){ l, l->type, l->stack_off };
    l->type      = type;
    l->stack_off = offset;
}

static void undo_moves(IRGen *g, int mark)
{
    while (g->move_count > mark) {
        const IRMove *m = &g->moves[--g->move_count];
        m->local->type      = m->type;
        m->local->stack_off = m->stack_off;
    }
}

static bool is_at(const IRLocal *l, const CastJoin *j)
{
    return l->stack_off == j->offset && strcmp(l->type, j->type) == 0;
}

static void emit_cast(IRGen *g, IRLocal *l, const char *type, int offset,
                      SrcLoc loc)
{
    int    size = type_size_of(&g->types, type);
    IROper v    = load_as(g, l, type, loc);
    ir_add_object(g->cur, offset, size);
    emit(g, IR_STORE_VAR, oper_stack(offset, size), v, oper_none(),
         is_unsigned(g, type) ? IR_IS_UNSIGNED : IR_IS_SIGNED, loc);
    move_local(g, l, type, offset);
}

/* Convert the variables to what the code below a branch, or the next round of
 * a loop, expects.  'scope' is the one around the branch or loop. */
static void emit_joins(IRGen *g, IRScope *scope, const CastJoin *j, SrcLoc loc)
{
    for (; j; j = j->next) {
        IRLocal *l = irgen_find_local(scope, j->name);
        if (!is_at(l, j)) emit_cast(g, l, j->type, j->offset, loc);
    }
}

/* All paths have converted their values */
static void move_to_joins(IRGen *g, IRScope *scope, const CastJoin *j)
{
    for (; j; j = j->next) {
        IRLocal *l = irgen_find_local(scope, j->name);
        if (!is_at(l, j)) move_local(g, l, j->type, j->offset);
    }
}

/* Emit copy-back stores for every 'update' parameter before a return.
 * Loads the current value, loads the saved caller-address from the
 * hidden slot, then writes back through the pointer (IR_STORE_IND). */
static void emit_update_writeback(IRGen *g, SrcLoc loc)
{
    const ASTFunction *fn = g->cur_ast;
    for (int i = 0; fn && i < fn->param_count; i++) {
        const ASTParam *p = &fn->params[i];
        if (!p->is_update) continue;

        const char *type = type_node_name(p->type_node);
        int         size = type_node_size(&g->types, p->type_node);
        IROper      addr = load_slot(g, p->wb_offset, 8, false, loc);
        if (is_aggregate(g, type)) {
            Place dst = { .base = addr };
            emit_copy(g, dst, stack_place(p->stack_offset), size, false, loc);
        } else {
            /* After 'update p as type', p is somewhere else and has another
             * type, but the variable of the caller has not */
            IROper v = load_as(g, g->params[i], type, loc);
            emit(g, IR_STORE_IND, addr, v, oper_none(), size, loc);
        }
    }
}

/* main() without a return type ends the program with exit code 0. */
static void emit_return(IRGen *g, IROper v, SrcLoc loc)
{
    if (v.kind == OPER_NONE && strcmp(g->cur->name, "main") == 0)
        v = oper_imm(0, 8);
    emit(g, v.kind == OPER_NONE ? IR_RET_VOID : IR_RET,
         oper_none(), v, oper_none(), 0, loc);
}

static void gen_return(IRGen *g, ASTStmt *st)
{
    /* The value may depend on update parameters, or even change them */
    IROper v = oper_none();
    if (st->return_stmt.value) v = gen_expr(g, st->return_stmt.value);
    emit_update_writeback(g, st->loc);
    emit_return(g, v, st->loc);
}

/* Jump to the label if the condition is 'when', and go on if it is not */
static void gen_condition(IRGen *g, ASTExpr *e, bool when, int label)
{
    if (e->kind == EXPR_UNARY && e->unary.op != TOK_MINUS) {
        gen_condition(g, e->unary.operand, !when, label);
        return;
    }
    if (e->kind == EXPR_BINARY &&
        (e->binary.op == TOK_AND || e->binary.op == TOK_OR)) {
        bool either = (e->binary.op == TOK_OR) == when;     /* one side is enough */
        int  skip   = either ? label : new_label(g);
        gen_condition(g, e->binary.left, either ? when : !when, skip);
        gen_condition(g, e->binary.right, when, label);
        if (!either) emit_label(g, skip, e->loc);
        return;
    }
    emit_branch(g, when ? IR_JNZ : IR_JZ, label, gen_expr(g, e), e->loc);
}

/* One way through a branch.  The next one starts with the old types again. */
static void gen_path(IRGen *g, const ASTStmt *st, ASTStmt **body, int count)
{
    int mark = g->move_count;
    gen_block(g, body, count);
    emit_joins(g, s_scope, st->joins, st->loc);
    undo_moves(g, mark);
}

static void gen_if(IRGen *g, ASTStmt *st)
{
    int else_lbl = new_label(g);
    int end_lbl  = new_label(g);

    /* Without 'else' there may be something to convert */
    bool has_else = st->if_stmt.else_body != NULL;
    for (const CastJoin *j = st->joins; j; j = j->next)
        if (!is_at(irgen_find_local(s_scope, j->name), j)) has_else = true;

    gen_condition(g, st->if_stmt.condition, false, has_else ? else_lbl : end_lbl);
    gen_path(g, st, st->if_stmt.body, st->if_stmt.body_count);

    if (has_else) {
        emit_jump(g, end_lbl, st->loc);
        emit_label(g, else_lbl, st->loc);
        gen_path(g, st, st->if_stmt.else_body, st->if_stmt.else_count);
    }
    emit_label(g, end_lbl, st->loc);
    move_to_joins(g, s_scope, st->joins);
}

/* ── Loops ────────────────────────────────────────────────── */

/* Make a loop the target of stop/skip */
static void enter_loop(IRGen *g, const ASTStmt *st, const char *flag,
                       int brk, int cont)
{
    if (g->loop_count == g->loop_cap) {
        int     cap = g->loop_cap ? g->loop_cap * 2 : 16;
        IRLoop *l   = arena_alloc(g->arena, (size_t)cap * sizeof(IRLoop));
        if (g->loop_count > 0)
            memcpy(l, g->loops, (size_t)g->loop_count * sizeof(IRLoop));
        g->loops    = l;
        g->loop_cap = cap;
    }
    g->loops[g->loop_count++] = (IRLoop){ flag, brk, cont, st->joins, s_scope };
}

static void leave_loop(IRGen *g)
{
    g->loop_count--;
}

/* stop or skip, optionally of an outer loop with a @flag */
static void gen_loop_jump(IRGen *g, const char *flag, bool is_break, SrcLoc loc)
{
    int i = g->loop_count - 1;
    while (flag && !(g->loops[i].flag && strcmp(g->loops[i].flag, flag) == 0)) i--;

    const IRLoop *loop = &g->loops[i];
    int           mark = g->move_count;
    emit_joins(g, loop->scope, loop->joins, loc);
    undo_moves(g, mark);
    emit_jump(g, is_break ? loop->brk : loop->cont, loc);
}

static void gen_while(IRGen *g, ASTStmt *st)
{
    int top_lbl = new_label(g);
    int end_lbl = new_label(g);
    enter_loop(g, st, st->while_loop.flag, end_lbl, top_lbl);

    emit_joins(g, s_scope, st->joins, st->loc);
    emit_label(g, top_lbl, st->loc);
    gen_condition(g, st->while_loop.condition, false, end_lbl);
    gen_path(g, st, st->while_loop.body, st->while_loop.body_count);
    emit_jump(g, top_lbl, st->loc);
    emit_label(g, end_lbl, st->loc);

    leave_loop(g);
}

static void gen_repeat(IRGen *g, ASTStmt *st)
{
    int top_lbl = new_label(g);
    int end_lbl = new_label(g);
    enter_loop(g, st, st->repeat_loop.flag, end_lbl, top_lbl);

    emit_joins(g, s_scope, st->joins, st->loc);
    emit_label(g, top_lbl, st->loc);
    gen_path(g, st, st->repeat_loop.body, st->repeat_loop.body_count);
    emit_jump(g, top_lbl, st->loc);
    emit_label(g, end_lbl, st->loc);

    leave_loop(g);
}

static void gen_for_range(IRGen *g, ASTStmt *st, int top_lbl, int step_lbl,
                          int end_lbl)
{
    ASTExpr    *rng  = st->for_loop.iterable;
    const char *type = st->for_loop.var_type;
    int         off  = st->for_loop.var_offset;
    int         sz   = type_size_of(&g->types, type);
    bool        uns  = is_unsigned(g, type);
    SrcLoc      loc  = st->loc;

    /* The bounds are evaluated once, before the first iteration */
    IROper start = gen_expr(g, rng->range.start);
    IROper end   = gen_expr(g, rng->range.end);
    IROper step  = oper_imm(1, sz);
    bool    step_known = true, step_unsigned = false;
    int64_t step_value = 1;
    if (rng->range.step) {
        const char *step_type = expr_type(rng->range.step);
        step_known    = const_int(rng->range.step, &step_value);
        step_unsigned = is_unsigned(g, step_type);
        step = gen_expr(g, rng->range.step);
        step = convert(g, step, type_size_of(&g->types, step_type),
                       step_unsigned, sz, uns, loc);
    }

    /* An end of another type is compared in 64 bits, where both fit */
    const char *end_type = expr_type(rng->range.end);
    bool        mixed    = strcmp(end_type, type) != 0;
    if (mixed)
        end = convert(g, end, type_size_of(&g->types, end_type),
                      is_unsigned(g, end_type), 8, false, loc);
    int  cmp_sz  = mixed ? 8 : sz;
    bool cmp_uns = mixed ? false : uns;

    ir_add_object(g->cur, off, sz);

    /* Which direction?  Without a constant step, find out at run time. */
    IROper down = oper_none();
    if (!step_known && !step_unsigned && !uns)
        down = gen_binary_op(g, IR_CMP_LT, step, oper_imm(0, sz), sz, false, loc);

    emit(g, IR_STORE_VAR, oper_stack(off, sz), start, oper_none(), 0, loc);

    emit_joins(g, s_scope->parent, st->joins, loc);
    emit_label(g, top_lbl, loc);
    IROper cur = load_slot(g, off, sz, uns, loc);
    if (mixed) cur = convert(g, cur, sz, uns, 8, false, loc);
    if (down.kind == OPER_NONE) {
        IROpcode done = step_value < 0 ? IR_CMP_LE : IR_CMP_GE;
        emit_branch(g, IR_JNZ, end_lbl,
                    gen_binary_op(g, done, cur, end, cmp_sz, cmp_uns, loc), loc);
    } else {
        int down_lbl = new_label(g);
        int body_lbl = new_label(g);
        emit_branch(g, IR_JNZ, down_lbl, down, loc);
        emit_branch(g, IR_JNZ, end_lbl,
                    gen_binary_op(g, IR_CMP_GE, cur, end, cmp_sz, cmp_uns, loc),
                    loc);
        emit_jump(g, body_lbl, loc);
        emit_label(g, down_lbl, loc);
        emit_branch(g, IR_JNZ, end_lbl,
                    gen_binary_op(g, IR_CMP_LE, cur, end, cmp_sz, cmp_uns, loc),
                    loc);
        emit_label(g, body_lbl, loc);
    }

    irgen_scope_add(g, st->for_loop.var_name, type, off);
    gen_path(g, st, st->for_loop.body, st->for_loop.body_count);

    emit_label(g, step_lbl, loc);
    IROper next = gen_arith(g, IR_ADD, load_slot(g, off, sz, uns, loc), step,
                            sz, uns, loc);
    emit(g, IR_STORE_VAR, oper_stack(off, sz), next, oper_none(), 0, loc);
    emit_jump(g, top_lbl, loc);
}

/* for x in arr:  =>  idx = 0
 *                    top:  when idx >= count: goto end
 *                          x = arr[idx]
 *                          <body>
 *                    step: idx += 1; goto top */
static void gen_for_each(IRGen *g, ASTStmt *st, int top_lbl, int step_lbl,
                         int end_lbl)
{
    ASTTypeNode *elem = st->for_loop.elem_type;
    int          esz  = type_node_size(&g->types, elem);
    int          off  = st->for_loop.var_offset;
    SrcLoc       loc  = st->loc;

    Place arr     = gen_place(g, st->for_loop.iterable);
    int   idx_off = alloc_hidden(g, 4);
    ir_add_object(g->cur, off, esz);
    emit(g, IR_STORE_VAR, oper_stack(idx_off, 4), oper_imm(0, 4), oper_none(),
         0, loc);

    emit_joins(g, s_scope->parent, st->joins, loc);
    emit_label(g, top_lbl, loc);
    IROper idx = load_slot(g, idx_off, 4, false, loc);
    emit_branch(g, IR_JNZ, end_lbl,
                gen_binary_op(g, IR_CMP_GE, idx,
                              oper_imm(st->for_loop.array_count, 4), 4, false,
                              loc), loc);

    idx = load_slot(g, idx_off, 4, false, loc);
    Place src = element_place(g, arr, idx, esz, st->for_loop.array_count, loc);
    if (is_aggregate(g, type_node_name(elem)))
        emit_copy(g, stack_place(off), src, esz, false, loc);
    else
        store_scalar(g, stack_place(off),
                     load_scalar(g, src, esz, is_unsigned(g, elem->simple.name), loc),
                     esz, loc);

    irgen_scope_add(g, st->for_loop.var_name, type_node_name(elem), off);
    gen_path(g, st, st->for_loop.body, st->for_loop.body_count);

    emit_label(g, step_lbl, loc);
    IROper next = gen_binary_op(g, IR_ADD, load_slot(g, idx_off, 4, false, loc),
                                oper_imm(1, 4), 4, false, loc);
    emit(g, IR_STORE_VAR, oper_stack(idx_off, 4), next, oper_none(), 0, loc);
    emit_jump(g, top_lbl, loc);
}

static void gen_for(IRGen *g, ASTStmt *st)
{
    int top_lbl  = new_label(g);
    int step_lbl = new_label(g);
    int end_lbl  = new_label(g);
    enter_loop(g, st, st->for_loop.flag, end_lbl, step_lbl);

    irgen_scope_push(g);
    if (st->for_loop.iterable->kind == EXPR_RANGE)
        gen_for_range(g, st, top_lbl, step_lbl, end_lbl);
    else
        gen_for_each(g, st, top_lbl, step_lbl, end_lbl);
    irgen_scope_pop(g);

    emit_label(g, end_lbl, st->loc);
    leave_loop(g);
}

static void gen_match(IRGen *g, ASTStmt *st)
{
    const char *type = expr_type(st->match.expr);
    int    size    = type_size_of(&g->types, type);
    int    end_lbl = new_label(g);
    IROper val     = gen_expr(g, st->match.expr);

    for (int a = 0; a < st->match.arm_count; a++) {
        ASTMatchArm *arm = &st->match.arms[a];
        int next_lbl = new_label(g);

        if (!arm->is_wildcard && arm->pattern) {
            IROper pv = gen_expr(g, arm->pattern);
            IROper ne = is_str(type)
                ? gen_str_compare(g, val, pv, true, st->loc)
                : gen_binary_op(g, IR_CMP_NE, val, pv, size, false, st->loc);
            emit_branch(g, IR_JNZ, next_lbl, ne, st->loc);
        }

        gen_path(g, st, arm->body, arm->body_count);
        emit_jump(g, end_lbl, st->loc);
        emit_label(g, next_lbl, st->loc);
    }

    gen_path(g, st, NULL, 0);
    emit_label(g, end_lbl, st->loc);
    move_to_joins(g, s_scope, st->joins);
}

static void gen_syscall(IRGen *g, ASTStmt *st)
{
    int n = st->syscall.arg_count;
    IROper *vals = n > 0 ? arena_alloc(g->arena, (size_t)n * sizeof(IROper)) : NULL;
    for (int i = 0; i < n; i++)
        vals[i] = gen_expr(g, st->syscall.args[i]);
    for (int i = 0; i < n; i++)
        emit(g, IR_ARG, oper_imm(i, 4), vals[i], oper_none(), 0, st->loc);
    emit(g, IR_SYSCALL, oper_none(), oper_imm(n, 4), oper_none(), 0, st->loc);
}

/* ── Update cast: update X as TYPE ───────────────────────── */

static void gen_update_cast(IRGen *g, ASTStmt *st)
{
    emit_cast(g, irgen_find_local(s_scope, st->update_cast.var_name),
              type_node_name(st->update_cast.target_type),
              st->update_cast.new_offset, st->loc);
}

/* ── Statement dispatch ───────────────────────────────────── */

static void gen_stmt(IRGen *g, ASTStmt *st)
{
    switch (st->kind) {
    case STMT_VAR_DECL:        gen_vardecl(g, st);           break;
    case STMT_ASSIGN:          gen_assign(g, st);            break;
    case STMT_COMPOUND_ASSIGN: gen_compound_assign(g, st);   break;
    case STMT_WRITE:           gen_write(g, st);             break;
    case STMT_IF:              gen_if(g, st);                break;
    case STMT_WHILE:           gen_while(g, st);             break;
    case STMT_REPEAT:          gen_repeat(g, st);            break;
    case STMT_FOR:             gen_for(g, st);               break;
    case STMT_MATCH:           gen_match(g, st);             break;
    case STMT_RETURN:          gen_return(g, st);            break;
    case STMT_SYSCALL:         gen_syscall(g, st);           break;
    case STMT_UPDATE_CAST:     gen_update_cast(g, st);       break;
    case STMT_EXPR:            gen_expr(g, st->expr_stmt.expr); break;
    case STMT_INDEX_ASSIGN: {
        ASTExpr target = { .kind = EXPR_INDEX, .loc = st->loc };
        ASTTypeNode *elem = st->index_assign.array->type_node->array.elem;
        target.inferred_type = type_node_name(elem);
        target.type_node     = elem->kind == TYPE_NODE_ARRAY ? elem : NULL;
        target.index.array   = st->index_assign.array;
        target.index.index   = st->index_assign.index;
        gen_element_assign(g, &target, st->index_assign.value, st->loc);
        break;
    }
    case STMT_FIELD_ASSIGN: {
        ASTExpr target = { .kind = EXPR_FIELD_ACCESS, .loc = st->loc };
        ASTExpr *obj   = st->field_assign.object;
        ASTTypeNode *mt = type_find_member(
            type_find_field(&g->types, expr_type(obj)),
            st->field_assign.member)->type_node;
        target.inferred_type       = type_node_name(mt);
        target.type_node           = mt->kind == TYPE_NODE_ARRAY ? mt : NULL;
        target.field_access.object = obj;
        target.field_access.member = st->field_assign.member;
        gen_element_assign(g, &target, st->field_assign.value, st->loc);
        break;
    }
    case STMT_BREAK:
        gen_loop_jump(g, st->break_stmt.flag, true, st->loc);
        break;
    case STMT_CONTINUE:
        gen_loop_jump(g, st->continue_stmt.flag, false, st->loc);
        break;
    }
}

/* ═════════════════════════════════════════════════════════════
 * Function IR generation
 * ═════════════════════════════════════════════════════════════ */

static void gen_function(IRGen *g, ASTFunction *fn, IRFunc *out)
{
    memset(out, 0, sizeof(*out));
    out->name                = fn->name;
    out->stack_size          = fn->stack_size;
    out->visible_param_count = fn->param_count;

    /* 'update' parameters are followed by one hidden address each */
    int update_count = 0;
    for (int i = 0; i < fn->param_count; i++)
        if (fn->params[i].is_update) update_count++;
    out->param_count = fn->param_count + update_count;

    IRFunc *prev = g->cur;
    int     mark = g->move_count;
    g->cur     = out;
    g->cur_ast = fn;
    irgen_scope_push(g);

    if (out->param_count > 0)
        out->param_info = arena_alloc(g->arena,
            (size_t)out->param_count * sizeof(IRParamInfo));

    g->params = arena_alloc(g->arena,
                            (size_t)(fn->param_count + 1) * sizeof(IRLocal *));

    for (int i = 0, hidden = fn->param_count; i < fn->param_count; i++) {
        ASTParam    *p    = &fn->params[i];
        IRParamInfo *info = &out->param_info[i];
        const char  *type = type_node_name(p->type_node);
        int          size = type_node_size(&g->types, p->type_node);

        add_variable(g, p->stack_offset, size, p->input_flag_offset);
        *info = (IRParamInfo){ .offset = p->stack_offset, .size = size,
                               .is_unsigned = is_unsigned(g, type), .result_of = -1 };
        if (is_aggregate(g, type)) {
            /* Passed by address, and copied */
            *info = (IRParamInfo){ .offset = alloc_hidden(g, 8), .size = 8,
                                   .copy_offset = p->stack_offset, .copy_size = size,
                                   .result_of = -1 };
            Place from = { .base = load_slot(g, info->offset, 8, false, fn->loc) };
            emit_copy(g, stack_place(p->stack_offset), from, size, false, fn->loc);
            out->takes_addresses = true;
        }
        if (p->is_update) {
            ir_add_object(out, p->wb_offset, 8);
            out->param_info[hidden++] =
                (IRParamInfo){ .offset = p->wb_offset, .size = 8, .result_of = i };
            out->takes_addresses = true;
        }
        g->params[i] = irgen_scope_add(g, p->name, type, p->stack_offset);
    }

    for (int i = 0; i < fn->body_count; i++)
        gen_stmt(g, fn->body[i]);

    /* Return at the end of the body.  A function that should have returned a
     * value there yields 0 instead of whatever a register holds. */
    if (out->instr_count == 0 ||
        (out->instrs[out->instr_count - 1].op != IR_RET &&
         out->instrs[out->instr_count - 1].op != IR_RET_VOID))
    {
        bool is_void = !fn->return_type ||
                       strcmp(type_node_name(fn->return_type), "void") == 0;
        emit_update_writeback(g, fn->loc);
        emit_return(g, is_void ? oper_none() : oper_imm(0, 8), fn->loc);
    }

    irgen_scope_pop(g);
    g->cur        = prev;
    g->cur_ast    = NULL;
    g->move_count = mark;
}

/* ═════════════════════════════════════════════════════════════
 * Public API
 * ═════════════════════════════════════════════════════════════ */

void ir_program_init(IRProgram *p, Arena *arena)
{
    memset(p, 0, sizeof(*p));
    p->arena = arena;
}

void ir_set_code(IRFunc *fn, const IRInstr *code, int count, Arena *arena)
{
    fn->instrs      = (IRInstr *)arena_alloc(arena, (size_t)count * sizeof(IRInstr));
    fn->instr_count = fn->instr_cap = count;
    if (count > 0) memcpy(fn->instrs, code, (size_t)count * sizeof(IRInstr));
}

void ir_generate(IRProgram *p, ASTProgram *ast)
{
    IRGen g;
    memset(&g, 0, sizeof(g));
    g.prog     = p;
    g.arena    = p->arena;
    g.types    = (TypeEnv){ ast->field_defs, ast->field_count,
                            ast->enum_defs, ast->enum_count };

    s_scope = NULL;   /* reset */

    /* ── Functions ────────────────────────────────────────── */
    if (ast->func_count > 0) {
        p->funcs = arena_alloc(g.arena, (size_t)ast->func_count * sizeof(IRFunc));
        p->func_cap = ast->func_count;
        for (int i = 0; i < ast->func_count; i++) {
            g.file = ast->functions[i].file;
            gen_function(&g, &ast->functions[i], &p->funcs[p->func_count]);
            p->func_count++;
        }
    }

    /* ── Top-level statements ─────────────────────────────── */
    if (ast->mode == MODE_SCRIPT) {
        memset(&p->top_level, 0, sizeof(IRFunc));
        p->top_level.name       = "__top_level__";
        p->top_level.stack_size = ast->top_stack_size;
        g.cur  = &p->top_level;
        g.file = ast->file;

        gen_block(&g, ast->statements, ast->stmt_count);

        /* End with exit */
        emit(&g, IR_RET_VOID, oper_none(), oper_none(), oper_none(),
             0, ast->loc);
    }
}

/* ═════════════════════════════════════════════════════════════
 * IR text dump  (for debugging: axisc --dump-ir)
 * ═════════════════════════════════════════════════════════════ */

static const char *opcode_names[] = {
    [IR_NOP]         = "nop",
    [IR_MOV]         = "mov",
    [IR_LOAD_IMM]    = "load_imm",
    [IR_LOAD_STR]    = "load_str",
    [IR_LOAD_VAR]    = "load_var",
    [IR_STORE_VAR]   = "store_var",
    [IR_ADD]         = "add",
    [IR_SUB]         = "sub",
    [IR_MUL]         = "mul",
    [IR_MULHI]       = "mulhi",
    [IR_DIV]         = "div",
    [IR_MOD]         = "mod",
    [IR_NEG]         = "neg",
    [IR_BIT_AND]     = "bit_and",
    [IR_BIT_OR]      = "bit_or",
    [IR_BIT_XOR]     = "bit_xor",
    [IR_SHL]         = "shl",
    [IR_SHR]         = "shr",
    [IR_ROL]         = "rol",
    [IR_CMP_EQ]      = "cmp_eq",
    [IR_CMP_NE]      = "cmp_ne",
    [IR_CMP_LT]      = "cmp_lt",
    [IR_CMP_LE]      = "cmp_le",
    [IR_CMP_GT]      = "cmp_gt",
    [IR_CMP_GE]      = "cmp_ge",
    [IR_LOG_NOT]     = "log_not",
    [IR_LABEL]       = "label",
    [IR_JMP]         = "jmp",
    [IR_JZ]          = "jz",
    [IR_JNZ]         = "jnz",
    [IR_ARG]         = "arg",
    [IR_CALL]        = "call",
    [IR_RET]         = "ret",
    [IR_RET_VOID]    = "ret_void",
    [IR_WRITE]       = "write",
    [IR_READ]        = "read",
    [IR_INDEX_LOAD]  = "idx_load",
    [IR_INDEX_STORE] = "idx_store",
    [IR_FIELD_LOAD]  = "fld_load",
    [IR_FIELD_STORE] = "fld_store",
    [IR_LEA]         = "lea",
    [IR_MEMCPY]      = "memcpy",
    [IR_STORE_IND]   = "store_ind",
    [IR_SEXT]        = "sext",
    [IR_ZEXT]        = "zext",
    [IR_TRUNC]       = "trunc",
    [IR_SYSCALL]     = "syscall",
    [IR_STR_CONCAT]  = "str_concat",
    [IR_STR_EQ]      = "str_eq",
    [IR_CMOV]        = "cmov",
};

static void dump_oper(FILE *f, IROper o)
{
    switch (o.kind) {
    case OPER_NONE:  fprintf(f, "_");    break;
    case OPER_TEMP:  fprintf(f, "t%d:%d", o.temp_id, o.size); break;
    case OPER_IMM:   fprintf(f, "#%" PRId64, o.imm); break;
    case OPER_STACK: fprintf(f, "[rbp%+d]:%d", o.stack_off, o.size); break;
    case OPER_LABEL: fprintf(f, "L%d", o.label_id); break;
    case OPER_FUNC:  fprintf(f, "@%s", o.func_name); break;
    case OPER_STR:   fprintf(f, "str[%d]", o.str_idx); break;
    }
}

static void dump_func(FILE *f, const IRFunc *fn)
{
    fprintf(f, "\nfunction %s (params=%d, stack=%d, temps=%d):\n",
            fn->name, fn->param_count, fn->stack_size, fn->temp_count);
    if (fn->object_count > 0) {
        fprintf(f, "    ; objects:");
        for (int i = 0; i < fn->object_count; i++)
            fprintf(f, " [rbp%+d]:%d", fn->objects[i].offset, fn->objects[i].size);
        fputc('\n', f);
    }
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_LABEL)
            fprintf(f, "  L%d:\n", ins->dest.label_id);
        else {
            const char *name = (ins->op < (int)AXIS_ARRAY_LEN(opcode_names)
                                && opcode_names[ins->op])
                               ? opcode_names[ins->op] : "???";
            fprintf(f, "    %-12s ", name);
            dump_oper(f, ins->dest);
            if (ins->src1.kind != OPER_NONE) {
                fprintf(f, ", ");
                dump_oper(f, ins->src1);
            }
            if (ins->src2.kind != OPER_NONE) {
                fprintf(f, ", ");
                dump_oper(f, ins->src2);
            }
            if (ins->scale || ins->disp)
                fprintf(f, "  * %d %+d", ins->scale, ins->disp);
            if (ins->extra)
                fprintf(f, "  ; extra=%d", ins->extra);
            fputc('\n', f);
        }
    }
}

void ir_dump(const IRProgram *p, FILE *out)
{
    fprintf(out, "=== AXIS IR Dump ===\n");
    fprintf(out, "String table (%d entries):\n", p->str_count);
    for (int i = 0; i < p->str_count; i++)
        fprintf(out, "  [%d] \"%s\"\n", i, p->strings[i]);

    for (int i = 0; i < p->func_count; i++)
        dump_func(out, &p->funcs[i]);

    if (p->top_level.instr_count > 0)
        dump_func(out, &p->top_level);
}
