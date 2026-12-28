/*
 * opt_alias.c – Which accesses can touch the same memory.
 *
 * All memory that a program changes is in stack frames.  An address starts as
 * the LEA of an object (see irmem.c) and only leaves the function as argument
 * of a call or through another variable.  The language has no pointers, so a
 * called function forgets every address before it returns.
 */

#include "axis_ssa.h"
#include "axis_opt.h"
#include <limits.h>
#include <string.h>
#include <stdlib.h>

/* What the value of a temp can point to */
typedef enum {
    PTR_NONE,       /* nothing: it is a number */
    PTR_FRAME,      /* the bytes [start, end) of the frame; from 0 on, the
                     * variables of the caller that no other parameter points to */
    PTR_ANY         /* a leaked object or memory outside of the frame */
} PtrKind;

typedef struct {
    PtrKind kind;
    int     start, end;
} Ptr;

struct MemInfo {
    const IRFunc *fn;
    int  temp_count;
    Ptr *ptr;           /* per temp */
    int *multiple;      /* per temp: a number that divides its value; 0 for a
                         * temp that is always 0 */
    Ptr *leaked;        /* parts of the frame whose address is in a variable */
    int  leaked_count, leaked_cap;
};

static const Ptr whole_frame = { PTR_FRAME, INT_MIN, INT_MAX };

static bool overlap(int a_start, int a_end, int b_start, int b_end)
{
    return a_start < b_end && b_start < a_end;
}

/* Everything that can be reached from the stack slot at offset.  extent is
 * the number of bytes if it is known, otherwise 0. */
static Ptr reach(const IRFunc *fn, int offset, int extent)
{
    if (extent > 0) return (Ptr){ PTR_FRAME, offset, offset + extent };
    const IRObject *o = ir_object_at(fn, offset);
    return o ? (Ptr){ PTR_FRAME, o->offset, o->offset + o->size } : whole_frame;
}

/* What a parameter points to */
static Ptr param_ptr(const IRFunc *fn, int offset)
{
    int64_t start = 0;
    for (int p = 0; p < fn->param_count; p++) {
        const IRParamInfo *info = &fn->param_info[p];
        int64_t end = start + info->copy_size;
        if (!info->exclusive) continue;
        if (end > INT_MAX) break;
        if (info->offset == offset) return (Ptr){ PTR_FRAME, (int)start, (int)end };
        start = end;
    }
    return (Ptr){ PTR_ANY, 0, 0 };
}

/* ── Analysis ─────────────────────────────────────────────── */

static int gcd(int a, int b)
{
    while (b) { int r = a % b; a = b; b = r; }
    return a;
}

static Ptr join(Ptr a, Ptr b)
{
    if (a.kind == PTR_NONE) return b;
    if (b.kind == PTR_NONE) return a;
    if (a.kind == PTR_ANY || b.kind == PTR_ANY) return (Ptr){ PTR_ANY, 0, 0 };
    return (Ptr){ PTR_FRAME, AXIS_MIN(a.start, b.start), AXIS_MAX(a.end, b.end) };
}

static Ptr oper_ptr(const MemInfo *m, const IROper *op)
{
    if (op->kind == OPER_TEMP && op->temp_id < m->temp_count)
        return m->ptr[op->temp_id];
    return (Ptr){ PTR_NONE, 0, 0 };
}

/* The part of the frame that the result of ins points to */
static Ptr result_ptr(const MemInfo *m, const IRInstr *ins)
{
    Ptr a = oper_ptr(m, &ins->src1);
    switch (ins->op) {
    case IR_LEA:
        return ins->src1.kind == OPER_STACK
             ? reach(m->fn, ins->src1.stack_off, ins->extra) : a;
    case IR_MOV: case IR_CMOV: case IR_SUB:
        return a;
    case IR_ADD: {
        /* An address plus a number, which may come from memory */
        Ptr b = oper_ptr(m, &ins->src2);
        if (a.kind == PTR_FRAME && b.kind == PTR_ANY) return a;
        if (b.kind == PTR_FRAME && a.kind == PTR_ANY) return b;
        return join(a, b);
    }
    case IR_LOAD_VAR:
        if (ins->dest.size == 8 && ins->src1.kind == OPER_STACK)
            return param_ptr(m->fn, ins->src1.stack_off);
        /* fall through */
    case IR_FIELD_LOAD: case IR_INDEX_LOAD: case IR_CALL:
        return (Ptr){ ins->dest.size == 8 ? PTR_ANY : PTR_NONE, 0, 0 };
    default:
        return (Ptr){ PTR_NONE, 0, 0 };
    }
}

static int oper_multiple(const MemInfo *m, const IROper *op)
{
    if (op->kind == OPER_IMM)
        return op->imm > -INT_MAX && op->imm < INT_MAX ? abs((int)op->imm) : 1;
    if (op->kind == OPER_TEMP && op->temp_id < m->temp_count)
        return m->multiple[op->temp_id];
    return 1;
}

static int result_multiple(const MemInfo *m, const IRInstr *ins)
{
    int a = oper_multiple(m, &ins->src1), b = oper_multiple(m, &ins->src2);
    int64_t r;
    switch (ins->op) {
    case IR_MOV: case IR_LOAD_IMM: case IR_TRUNC: r = a; break;
    case IR_ADD: case IR_SUB: r = gcd(a, b); break;
    case IR_MUL: r = (int64_t)a * b; break;
    case IR_SHL:
        if (ins->src2.kind != OPER_IMM || ins->src2.imm < 0 || ins->src2.imm > 30)
            return 1;
        r = (int64_t)a << ins->src2.imm;
        break;
    default: return 1;
    }
    if (r > INT_MAX) return 1;
    /* What wraps around at 2^32 is still a multiple of a power of two */
    bool exact = ins->op == IR_MOV || ins->op == IR_LOAD_IMM ||
                 ((ins->op == IR_ADD || ins->op == IR_MUL || ins->op == IR_SHL) &&
                  ins->extra == IR_IN_RANGE);
    return exact ? (int)r : (int)(r & -r);
}

/* The value of a temp can also be what src says.  Returns true if that is new. */
static bool flow(MemInfo *m, int temp, Ptr p, int multiple)
{
    Ptr old = m->ptr[temp], now = join(old, p);
    int common = gcd(m->multiple[temp], multiple);
    bool changed = now.kind != old.kind || now.start != old.start ||
                   now.end != old.end || common != m->multiple[temp];
    m->ptr[temp] = now;
    m->multiple[temp] = common;
    return changed;
}

static bool flow_phis(MemInfo *m, const SSAFunc *sf)
{
    bool changed = false;
    for (int b = 0; sf && b < sf->block_count; b++) {
        const SSABlock *blk = &sf->blocks[b];
        for (int p = 0; p < blk->phi_count; p++) {
            const SSAPhi *phi = &blk->phis[p];
            if (phi->eliminated || phi->dest < 0) continue;
            for (int a = 0; a < phi->arg_count; a++)
                if (phi->args[a] >= 0)
                    changed |= flow(m, phi->dest, m->ptr[phi->args[a]],
                                    m->multiple[phi->args[a]]);
        }
    }
    return changed;
}

/* The address p was put somewhere, where it can be taken from again */
static void leak(MemInfo *m, Ptr p)
{
    if (p.kind != PTR_FRAME) return;
    for (int i = 0; i < m->leaked_count; i++)
        if (m->leaked[i].start <= p.start && m->leaked[i].end >= p.end) return;
    if (m->leaked_count == m->leaked_cap) {
        m->leaked_cap = m->leaked_cap ? m->leaked_cap * 2 : 8;
        m->leaked = (Ptr *)xrealloc(m->leaked, (size_t)m->leaked_cap * sizeof(Ptr));
    }
    m->leaked[m->leaked_count++] = p;
}

static void find_leaks(MemInfo *m, const SSAFunc *sf)
{
    for (int i = 0; i < m->fn->instr_count; i++) {
        const IRInstr *ins = &m->fn->instrs[i];
        switch (ins->op) {
        case IR_STORE_VAR: case IR_STORE_IND: case IR_RET:
            leak(m, oper_ptr(m, &ins->src1));
            break;
        case IR_FIELD_STORE: case IR_INDEX_STORE:
            leak(m, oper_ptr(m, &ins->src2));
            break;
        case IR_MOV: case IR_CMOV: case IR_ADD: case IR_SUB: case IR_LEA:
            /* Mixed with an unknown address */
            if (oper_ptr(m, &ins->dest).kind == PTR_ANY) {
                leak(m, oper_ptr(m, &ins->src1));
                leak(m, oper_ptr(m, &ins->src2));
            }
            break;
        default:
            break;
        }
    }
    for (int b = 0; sf && b < sf->block_count; b++) {
        const SSABlock *blk = &sf->blocks[b];
        for (int p = 0; p < blk->phi_count; p++) {
            const SSAPhi *phi = &blk->phis[p];
            if (phi->eliminated || phi->dest < 0 ||
                m->ptr[phi->dest].kind != PTR_ANY)
                continue;
            for (int a = 0; a < phi->arg_count; a++)
                if (phi->args[a] >= 0) leak(m, m->ptr[phi->args[a]]);
        }
    }
}

static MemInfo *analyze(const IRFunc *fn, const SSAFunc *sf)
{
    MemInfo *m = (MemInfo *)xcalloc(1, sizeof(MemInfo));
    m->fn = fn;
    m->temp_count = sf ? AXIS_MAX(sf->ssa_temp_count, fn->temp_count) : fn->temp_count;
    m->ptr      = (Ptr *)xcalloc((size_t)m->temp_count + 1, sizeof(Ptr));
    m->multiple = (int *)xcalloc((size_t)m->temp_count + 1, sizeof(int));

    bool changed = true;
    while (changed) {
        changed = flow_phis(m, sf);
        for (int i = 0; i < fn->instr_count; i++) {
            const IRInstr *ins = &fn->instrs[i];
            if (ins->op == IR_NOP || ins->dest.kind != OPER_TEMP ||
                !ir_defines(ins, ins->dest.temp_id))
                continue;
            changed |= flow(m, ins->dest.temp_id, result_ptr(m, ins),
                            result_multiple(m, ins));
        }
    }
    find_leaks(m, sf);
    return m;
}

MemInfo *mem_analyze(const IRFunc *fn)
{
    return analyze(fn, NULL);
}

MemInfo *ssa_mem_analyze(const SSAFunc *sf)
{
    return analyze(sf->ir_func, sf);
}

void mem_free(MemInfo *m)
{
    free(m->ptr);
    free(m->multiple);
    free(m->leaked);
    free(m);
}

/* ── Queries ──────────────────────────────────────────────── */

/* Can the address in op point to one of the bytes [start, end)? */
static bool points_into(const MemInfo *m, const IROper *op, int start, int end)
{
    Ptr p = oper_ptr(m, op);
    if (p.kind == PTR_FRAME) return overlap(p.start, p.end, start, end);
    if (p.kind == PTR_NONE)  return true;       /* not analyzed */
    for (int i = 0; i < m->leaked_count; i++)
        if (overlap(m->leaked[i].start, m->leaked[i].end, start, end)) return true;
    return false;
}

/* Code that is never reached can have indices far outside of the array.  They
 * must not look like valid ones. */
static int limited(int64_t offset)
{
    return offset < INT_MIN ? INT_MIN : offset > INT_MAX ? INT_MAX : (int)offset;
}

bool mem_access(const IRInstr *ins, MemAccess *a)
{
    static const IROper none = { 0 };
    const IROper *base, *index = &none;
    a->scale = 1;
    a->disp  = 0;
    a->size  = ins->extra & 0xFF;
    a->is_store = false;

    switch (ins->op) {
    case IR_LOAD_VAR:
        base = &ins->src1;
        a->size = ins->src1.size;
        break;
    case IR_STORE_VAR:
        base = &ins->dest;
        a->size = ins->dest.size;
        a->is_store = true;
        break;
    case IR_FIELD_LOAD:
        base = &ins->src1;
        a->disp = (int)ins->src2.imm;
        break;
    case IR_FIELD_STORE:
        base = &ins->dest;
        a->disp = (int)ins->src1.imm;
        a->is_store = true;
        break;
    case IR_STORE_IND:
        base = &ins->dest;
        a->is_store = true;
        break;
    case IR_INDEX_LOAD:
        base  = &ins->src1;
        index = &ins->src2;
        break;
    case IR_INDEX_STORE:
        base  = &ins->dest;
        index = &ins->src1;
        a->is_store = true;
        break;
    default:
        return false;
    }

    if (a->size == 0) a->size = 8;
    if (index != &none) {
        a->scale = ins->scale ? ins->scale : a->size;
        a->disp  = ins->disp;
    }
    a->base  = *base;
    a->index = *index;
    if (index->kind == OPER_IMM) {
        a->disp = limited(a->disp + (int64_t)limited(index->imm) * a->scale);
        a->index = none;
    }
    return true;
}

/* The bytes of the frame that an access with a stack base can touch */
static Ptr access_range(const MemInfo *m, const MemAccess *a)
{
    int offset = a->base.stack_off;
    if (a->index.kind == OPER_NONE)
        return (Ptr){ PTR_FRAME, limited((int64_t)offset + a->disp),
                      limited((int64_t)offset + a->disp + a->size) };
    return reach(m->fn, offset, a->base.size > a->size ? a->base.size : 0);
}

static bool access_hits(const MemInfo *m, const MemAccess *a, int start, int end)
{
    if (a->base.kind != OPER_STACK) return points_into(m, &a->base, start, end);
    Ptr p = access_range(m, a);
    return overlap(p.start, p.end, start, end);
}

/* Does a call get an address of the bytes [start, end)? */
static bool call_reaches(const MemInfo *m, const IRInstr *call, bool writes,
                         int start, int end)
{
    int left = (int)(call->op == IR_CALL ? call->src2.imm : call->src1.imm);
    for (const IRInstr *arg = call - 1; left > 0 && arg >= m->fn->instrs; arg--) {
        if (arg->op == IR_NOP) continue;
        if (arg->op != IR_ARG) return true;     /* cannot happen */
        left--;
        if (writes && arg->extra == IR_READ_ONLY) continue;
        if (arg->src1.kind == OPER_TEMP && arg->src1.size == 8 &&
            oper_ptr(m, &arg->src1).kind != PTR_NONE &&
            points_into(m, &arg->src1, start, end))
            return true;
    }
    return false;
}

/* Does a copy to or from the place 'side' touch the bytes [start, end)? */
static bool copy_hits(const MemInfo *m, const IRInstr *copy, const IROper *side,
                      int start, int end)
{
    if (side->kind == OPER_STACK)
        return overlap(side->stack_off, side->stack_off + (int)copy->src2.imm,
                       start, end);
    return points_into(m, side, start, end);
}

bool mem_may_write(const MemInfo *m, const IRInstr *ins, int start, int end)
{
    MemAccess a;
    if (mem_access(ins, &a)) return a.is_store && access_hits(m, &a, start, end);
    if (ins->op == IR_MEMCPY) return copy_hits(m, ins, &ins->dest, start, end);
    if (ins->op == IR_CALL || ins->op == IR_SYSCALL)
        return call_reaches(m, ins, true, start, end);
    return false;
}

bool mem_may_read(const MemInfo *m, const IRInstr *ins, int start, int end)
{
    MemAccess a;
    if (mem_access(ins, &a)) return !a.is_store && access_hits(m, &a, start, end);
    if (ins->op == IR_MEMCPY)
        return ins->src1.kind != OPER_IMM && copy_hits(m, ins, &ins->src1, start, end);
    if (ins->op == IR_CALL || ins->op == IR_SYSCALL)
        return call_reaches(m, ins, false, start, end);
    return false;
}

/* The bytes that points_into() says yes to */
static void visit_target(const MemInfo *m, const IROper *op, MemVisitor visit, void *data)
{
    Ptr p = oper_ptr(m, op);
    if (p.kind == PTR_NONE) p = whole_frame;    /* not analyzed */
    if (p.kind == PTR_FRAME) {
        visit(data, p.start, p.end);
        return;
    }
    for (int i = 0; i < m->leaked_count; i++)
        visit(data, m->leaked[i].start, m->leaked[i].end);
}

void mem_visit_reads(const MemInfo *m, const IRInstr *ins, MemVisitor visit, void *data)
{
    MemAccess a;
    if (mem_access(ins, &a)) {
        if (a.is_store) return;
        if (a.base.kind != OPER_STACK) {
            visit_target(m, &a.base, visit, data);
        } else {
            Ptr p = access_range(m, &a);
            visit(data, p.start, p.end);
        }
    } else if (ins->op == IR_MEMCPY && ins->src1.kind == OPER_STACK) {
        visit(data, ins->src1.stack_off, ins->src1.stack_off + (int)ins->src2.imm);
    } else if (ins->op == IR_MEMCPY && ins->src1.kind != OPER_IMM) {
        visit_target(m, &ins->src1, visit, data);
    } else if (ins->op == IR_CALL || ins->op == IR_SYSCALL) {
        /* As in call_reaches() */
        int left = (int)(ins->op == IR_CALL ? ins->src2.imm : ins->src1.imm);
        for (const IRInstr *arg = ins - 1; left > 0 && arg >= m->fn->instrs; arg--) {
            if (arg->op == IR_NOP) continue;
            if (arg->op != IR_ARG) {
                visit(data, INT_MIN, INT_MAX);  /* cannot happen */
                return;
            }
            left--;
            if (arg->src1.kind == OPER_TEMP && arg->src1.size == 8 &&
                oper_ptr(m, &arg->src1).kind != PTR_NONE)
                visit_target(m, &arg->src1, visit, data);
        }
    }
}

bool mem_store_range(const MemInfo *m, const IRInstr *ins, int *start, int *end)
{
    MemAccess a;
    Ptr p;
    if (mem_access(ins, &a) && a.is_store)
        p = a.base.kind == OPER_STACK ? access_range(m, &a) : oper_ptr(m, &a.base);
    else if (ins->op == IR_MEMCPY && ins->dest.kind == OPER_STACK)
        p = (Ptr){ PTR_FRAME, ins->dest.stack_off,
                   ins->dest.stack_off + (int)ins->src2.imm };
    else if (ins->op == IR_MEMCPY)
        p = oper_ptr(m, &ins->dest);
    else
        return false;
    *start = p.start;
    *end   = p.end;
    return p.kind == PTR_FRAME && p.start < 0;
}

bool mem_exact_store(const IRInstr *ins, int *start, int *end)
{
    MemAccess a;
    if (ins->op == IR_MEMCPY && ins->dest.kind == OPER_STACK) {
        *start = ins->dest.stack_off;
        *end   = *start + (int)ins->src2.imm;
        return true;
    }
    if (!mem_access(ins, &a) || !a.is_store || a.base.kind != OPER_STACK ||
        a.index.kind != OPER_NONE)
        return false;
    *start = limited((int64_t)a.base.stack_off + a.disp);
    *end   = limited((int64_t)*start + a.size);
    return true;
}

static bool same_temp(const IROper *a, const IROper *b)
{
    return a->kind == OPER_TEMP && b->kind == OPER_TEMP && a->temp_id == b->temp_id;
}

bool mem_accesses_overlap(const MemInfo *m, const MemAccess *a, const MemAccess *b,
                          bool same_values)
{
    bool stack_a = a->base.kind == OPER_STACK, stack_b = b->base.kind == OPER_STACK;
    if (stack_a && stack_b) {
        Ptr pa = access_range(m, a), pb = access_range(m, b);
        if (!overlap(pa.start, pa.end, pb.start, pb.end)) return false;
    } else if (stack_a || stack_b) {
        Ptr p = access_range(m, stack_a ? a : b);
        return points_into(m, stack_a ? &b->base : &a->base, p.start, p.end);
    } else {
        Ptr pa = oper_ptr(m, &a->base), pb = oper_ptr(m, &b->base);
        if (pa.kind == PTR_FRAME && !points_into(m, &b->base, pa.start, pa.end))
            return false;
        if (pb.kind == PTR_FRAME && !points_into(m, &a->base, pb.start, pb.end))
            return false;
        if (!same_temp(&a->base, &b->base) || !same_values) return true;
    }

    /* The same base: compare how far the places are apart */
    int64_t distance = (int64_t)a->disp - b->disp;
    if (stack_a) distance += (int64_t)a->base.stack_off - b->base.stack_off;

    bool same_index = a->index.kind == b->index.kind &&
                      (a->index.kind == OPER_NONE ||
                       (same_values && same_temp(&a->index, &b->index) &&
                        a->scale == b->scale));
    if (same_index) return distance < b->size && -distance < a->size;

    /* The rest of the addresses differs by a multiple of this: members of
     * different array elements */
    int64_t step = 0;
    if (a->index.kind != OPER_NONE)
        step = (int64_t)oper_multiple(m, &a->index) * a->scale;
    if (b->index.kind != OPER_NONE) {
        int64_t r, t = (int64_t)oper_multiple(m, &b->index) * b->scale;
        while (t) { r = step % t; step = t; t = r; }
    }
    if (step == 0) return distance < b->size && -distance < a->size;
    distance %= step;
    if (distance < 0) distance += step;
    return distance < b->size || distance + a->size > step;
}

/* The part of the frame that an access can touch, everything if it can also be
 * outside of the frame */
static Ptr touched(const MemInfo *m, const MemAccess *a)
{
    Ptr p = a->base.kind == OPER_STACK ? access_range(m, a) : oper_ptr(m, &a->base);
    return p.kind == PTR_FRAME ? p : (Ptr){ PTR_ANY, INT_MIN, INT_MAX };
}

static bool touches_unknown(const IRInstr *ins)
{
    return ins->op == IR_CALL || ins->op == IR_SYSCALL || ins->op == IR_MEMCPY;
}

bool mem_writes(const MemInfo *m, const IRInstr *ins, const MemAccess *a,
                bool same_values)
{
    MemAccess b;
    if (mem_access(ins, &b))
        return b.is_store && mem_accesses_overlap(m, a, &b, same_values);
    Ptr p = touched(m, a);
    if (p.kind == PTR_ANY) return touches_unknown(ins);
    return mem_may_write(m, ins, p.start, p.end);
}

bool mem_conflict(const MemInfo *m, const IRInstr *access, const IRInstr *other,
                  bool same_values)
{
    MemAccess a, b;
    if (!mem_access(access, &a)) return true;
    if (mem_access(other, &b))
        return (a.is_store || b.is_store) &&
               mem_accesses_overlap(m, &a, &b, same_values);
    Ptr p = touched(m, &a);
    if (p.kind == PTR_ANY) return touches_unknown(other);
    return mem_may_write(m, other, p.start, p.end) ||
           (a.is_store && mem_may_read(m, other, p.start, p.end));
}
