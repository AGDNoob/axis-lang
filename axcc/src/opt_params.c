/*
 * opt_params.c – Arrays and fields that a function gets as a parameter.
 */

#include "axis_opt.h"
#include <stdlib.h>
#include <string.h>

/* ═════════════════════════════════════════════════════════════
 * Parameters without a copy
 *
 * The caller passes the address of an array or field, and the
 * function starts with a copy of all of it.  With 'update', the
 * copy is written back before each return.  The function can use
 * the variable of the caller instead if nobody sees a difference:
 *
 *   without 'update', if it never changes its copy.  The variable
 *   stays the same while the function needs it: others are
 *   written back at the very end, after the result is calculated.
 *
 *   with 'update', if no other address that it gets belongs to the
 *   same variable, as in f(a, a).  This has to hold for all calls
 *   in the program.
 *
 * Small ones are still copied if all accesses have fixed places:
 * then every member gets a register of its own.
 * ═════════════════════════════════════════════════════════════ */

#define MAX_IN_REGISTERS 128    /* bytes */

/* What a temp or operand points to */
typedef enum {
    AT_UNKNOWN,
    AT_FRAME,       /* bytes of the own frame */
    AT_COPY,        /* bytes of the copy of a parameter */
    AT_CALLER,      /* the variable of the caller that belongs to a parameter */
    AT_RESULT       /* where an 'update' parameter is written back */
} PlaceKind;

typedef struct {
    PlaceKind kind;
    int       param;
    int       start, end;       /* the address is in here */
    bool      exact;            /* and it is start */
} Place;

typedef struct {
    bool aliased;               /* another address can belong to its variable */
    bool other_use;             /* something that this pass does not know */
    bool written;
    bool in_memory;             /* no registers: index, or address passed on */
    int  pointer;               /* temp with the address of the variable */
} Param;

typedef struct {
    IRProgram *ir;
    FuncNames  names;
    Param    **params;          /* per function, or NULL if it gets no address */
    Place     *temps;           /* of the current function */
    Place     *args;            /* of the current call */
    int        arg_cap;
} Sharing;

static const Place nowhere = { AT_UNKNOWN, 0, 0, 0, false };

/* Is the parameter the address of an array or field? */
static bool is_copied(const IRFunc *fn, int p)
{
    return fn->param_info[p].copy_size > 0;
}

/* ── Where addresses come from ────────────────────────────── */

static Place frame_place(const IRFunc *fn, int offset)
{
    for (int p = 0; p < fn->param_count; p++) {
        const IRParamInfo *info = &fn->param_info[p];
        int at = offset - info->copy_offset;
        if (at >= 0 && at < info->copy_size)
            return (Place){ AT_COPY, p, at, info->copy_size, true };
    }
    const IRObject *o = ir_object_at(fn, offset);
    return o ? (Place){ AT_FRAME, 0, offset, o->offset + o->size, true } : nowhere;
}

static Place place_of(const Sharing *s, const IRFunc *fn, const IROper *op)
{
    if (op->kind == OPER_STACK) return frame_place(fn, op->stack_off);
    if (op->kind == OPER_TEMP)  return s->temps[op->temp_id];
    return nowhere;
}

static Place lea_place(const Sharing *s, const IRFunc *fn, const IRInstr *ins)
{
    Place at = place_of(s, fn, &ins->src1);
    if (at.kind == AT_UNKNOWN) return at;
    if (at.exact && ins->src2.kind == OPER_NONE) {
        at.start += ins->disp;
        if (ins->extra > 0) at.end = AXIS_MIN(at.end, at.start + ins->extra);
        return at;
    }
    /* Somewhere in the same variable */
    if (at.kind == AT_FRAME) {
        const IRObject *o = ir_object_at(fn, at.start);
        at.start = o->offset;
        at.end   = o->offset + o->size;
    } else {
        at.start = 0;
        at.end   = fn->param_info[at.param].copy_size;
    }
    at.exact = false;
    return at;
}

/* What the result of ins points to */
static Place result_place(const Sharing *s, const IRFunc *fn, const IRInstr *ins)
{
    if (ins->op == IR_LEA) return lea_place(s, fn, ins);
    if (ins->op != IR_LOAD_VAR || ins->src1.kind != OPER_STACK || ins->dest.size != 8)
        return nowhere;
    for (int p = 0; p < fn->param_count; p++) {
        const IRParamInfo *info = &fn->param_info[p];
        if (info->offset != ins->src1.stack_off) continue;
        if (info->result_of >= 0) return (Place){ AT_RESULT, info->result_of, 0, 0, true };
        if (is_copied(fn, p)) return (Place){ AT_CALLER, p, 0, info->copy_size, true };
    }
    return nowhere;
}

/* ── What a function does with its parameters ─────────────── */

/* The operand op of ins points to 'at', the operand on the other side of a
 * copy to 'other' */
static void note_use(Param *p, const IRInstr *ins, const IROper *op, Place at,
                     Place other)
{
    bool is_dest = op == &ins->dest, is_base = op == &ins->src1;
    if (at.kind == AT_CALLER || at.kind == AT_RESULT) {
        /* Only the copies at the start and at the end use these */
        if (ins->op != IR_MEMCPY || is_dest != (at.kind == AT_RESULT) ||
            other.kind != AT_COPY || other.param != at.param)
            p->other_use = true;
        return;
    }

    switch (ins->op) {
    case IR_LEA: case IR_INDEX_LOAD:
        if (!is_base) p->other_use = true;
        if (ins->src2.kind == OPER_TEMP) p->in_memory = true;
        break;
    case IR_LOAD_VAR: case IR_FIELD_LOAD:
        if (!is_base) p->other_use = true;
        break;
    case IR_INDEX_STORE: case IR_STORE_VAR: case IR_FIELD_STORE: case IR_STORE_IND:
        if (!is_dest) p->other_use = true;
        if (ins->op == IR_INDEX_STORE && ins->src1.kind == OPER_TEMP) p->in_memory = true;
        p->written = true;
        break;
    case IR_ARG:
        p->in_memory = true;
        if (ins->extra != IR_READ_ONLY) p->written = true;
        break;
    case IR_MEMCPY:
        if ((other.kind == AT_CALLER || other.kind == AT_RESULT) &&
            other.param == at.param)
            break;
        p->in_memory = true;
        if (is_dest) p->written = true;
        break;
    default:
        p->other_use = true;
        break;
    }
}

/* Can two addresses that a function passes on belong to the same bytes?  Two of
 * its parameters: if one of them can change, it either has a copy of its own,
 * or nothing else belongs to its variable. */
static bool can_overlap(Place a, Place b)
{
    if (a.kind == AT_UNKNOWN || b.kind == AT_UNKNOWN) return true;
    if (a.kind != b.kind || a.param != b.param) return false;
    return a.start < b.end && b.start < a.end;
}

static void look_at_call(Sharing *s, const IRFunc *fn, const IRInstr *call)
{
    int callee = ir_find_func(&s->names, s->ir, call->src1.func_name);
    if (callee < 0 || !s->params[callee]) return;
    const IRFunc *to     = &s->ir->funcs[callee];
    Param        *params = s->params[callee];

    if (to->param_count > s->arg_cap) {
        s->arg_cap = to->param_count * 2;
        s->args = (Place *)xrealloc(s->args, (size_t)s->arg_cap * sizeof(Place));
    }
    for (int a = 0; a < to->param_count; a++) s->args[a] = nowhere;
    for (const IRInstr *arg = call - to->param_count; arg < call; arg++)
        s->args[arg->dest.imm] = place_of(s, fn, &arg->src1);

    for (int p = 0; p < to->param_count; p++) {
        if (!is_copied(to, p)) continue;
        for (int o = 0; o < to->param_count; o++) {
            Place a = s->args[p], b = s->args[o];
            if (to->param_info[o].result_of == p) {
                /* Not if the variable itself could not be passed */
                if (a.kind != b.kind || a.param != b.param || a.start != b.start ||
                    !a.exact || !b.exact)
                    params[p].aliased = true;
            } else if (o != p && (is_copied(to, o) || to->param_info[o].result_of >= 0)) {
                params[p].aliased |= can_overlap(a, b);
            }
        }
    }
}

static void look_at(Sharing *s, const IRFunc *fn, Param *params)
{
    s->temps = (Place *)xcalloc((size_t)fn->temp_count + 1, sizeof(Place));
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_CALL) look_at_call(s, fn, ins);

        bool  dest_used = ir_reads_dest(ins->op) || ins->op == IR_STORE_VAR;
        Place d = dest_used ? place_of(s, fn, &ins->dest) : nowhere;
        Place a = place_of(s, fn, &ins->src1), b = place_of(s, fn, &ins->src2);
        if (d.kind > AT_FRAME) note_use(&params[d.param], ins, &ins->dest, d, a);
        if (a.kind > AT_FRAME) note_use(&params[a.param], ins, &ins->src1, a, d);
        if (b.kind > AT_FRAME) note_use(&params[b.param], ins, &ins->src2, b, d);

        if (ins->dest.kind != OPER_TEMP || dest_used) continue;
        Place at = s->temps[ins->dest.temp_id] = result_place(s, fn, ins);
        if (at.kind == AT_CALLER) params[at.param].pointer = ins->dest.temp_id;
    }
    free(s->temps);
}

/* ── Using the variable of the caller ─────────────────────── */

static bool can_share(const IRFunc *fn, const Param *params, int p)
{
    const Param       *u    = &params[p];
    const IRParamInfo *info = &fn->param_info[p];
    if (!is_copied(fn, p) || u->other_use || u->pointer < 0) return false;
    if (!u->in_memory && info->copy_size <= MAX_IN_REGISTERS) return false;

    for (int q = 0; q < fn->param_count; q++)
        if (fn->param_info[q].result_of == p) return !u->aliased;
    return !u->written;
}

static bool is_marked(const bool *marks, const IROper *op)
{
    return op->kind == OPER_TEMP && marks[op->temp_id];
}

/* Parameter p does not get a copy any more */
static void use_variable(IRFunc *fn, int p, int pointer)
{
    const IRParamInfo *info = &fn->param_info[p];
    IROper base = { .kind = OPER_TEMP, .size = 8, .temp_id = pointer };
    /* Temps with the address of the variable: from it to the copy, and back */
    bool  *outside = (bool *)xcalloc((size_t)fn->temp_count + 1, sizeof(bool));
    outside[pointer] = true;

    for (int i = 0; i < fn->instr_count; i++) {
        IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_LOAD_VAR && ins->src1.kind == OPER_STACK)
            for (int q = 0; q < fn->param_count; q++)
                if (fn->param_info[q].result_of == p &&
                    fn->param_info[q].offset == ins->src1.stack_off)
                    outside[ins->dest.temp_id] = true;

        if (ins->op == IR_MEMCPY && (is_marked(outside, &ins->src1) ||
                                     is_marked(outside, &ins->dest))) {
            *ins = (IRInstr){ .op = IR_NOP };
            continue;
        }

        bool    stores = ins->op == IR_STORE_VAR || ins->op == IR_INDEX_STORE;
        IROper *place  = stores ? &ins->dest : &ins->src1;
        if (place->kind != OPER_STACK) continue;
        int at = place->stack_off - info->copy_offset;
        if (at < 0 || at >= info->copy_size) continue;

        IROper offset = { .kind = OPER_IMM, .size = 4, .imm = at };
        if (ins->op == IR_LOAD_VAR) {
            ins->op    = IR_FIELD_LOAD;
            ins->extra = place->size | (ins->extra ? 0x100 : 0);
            ins->src2  = offset;
        } else if (ins->op == IR_STORE_VAR) {
            ins->op    = IR_FIELD_STORE;
            ins->extra = place->size;
            ins->src2  = ins->src1;
            ins->src1  = offset;
        } else {
            ins->disp += at;                    /* LEA, INDEX_LOAD, INDEX_STORE */
        }
        *place = base;
    }
    free(outside);
}

void opt_share_params(IRProgram *ir)
{
    Sharing s = { .ir = ir };
    bool    any = false;
    s.params = (Param **)xcalloc((size_t)ir->func_count + 1, sizeof(Param *));
    for (int f = 0; f < ir->func_count; f++) {
        const IRFunc *fn = &ir->funcs[f];
        if (!fn->takes_addresses) continue;
        any = true;
        s.params[f] = (Param *)xcalloc((size_t)fn->param_count, sizeof(Param));
        for (int p = 0; p < fn->param_count; p++) s.params[f][p].pointer = -1;
    }

    if (any) {
        ir_name_funcs(&s.names, ir);
        for (int f = 0; f < ir->func_count; f++) look_at(&s, &ir->funcs[f], s.params[f]);
        look_at(&s, &ir->top_level, NULL);
        ir_free_names(&s.names);
    }
    for (int f = 0; f < ir->func_count; f++) {
        IRFunc *fn     = &ir->funcs[f];
        Param  *params = s.params[f];
        bool    shared = false;
        for (int p = 0; params && p < fn->param_count; p++) {
            fn->param_info[p].exclusive = is_copied(fn, p) && !params[p].aliased;
            if (!can_share(fn, params, p)) continue;
            use_variable(fn, p, params[p].pointer);
            shared = true;
        }
        if (shared) {
            opt_remove_unused(fn);
            ir_shrink_frame(fn);
        }
        free(params);
    }
    free(s.params);
    free(s.args);
}
