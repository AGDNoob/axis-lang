/*
 * irmem.c – Which bytes of the stack frame belong together, and the functions
 * of a program by name.
 *
 * Every variable, parameter and hidden slot is one object.  An address that is
 * calculated from an object never leaves it, because an array index outside of
 * the array is not valid.  So an access to one object cannot touch another.
 */

#include "axis_ir.h"
#include <stdlib.h>
#include <string.h>

/* The first object that ends above offset, or object_count */
static int find_object(const IRFunc *fn, int offset)
{
    int lo = 0, hi = fn->object_count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        const IRObject *o = &fn->objects[mid];
        if (o->offset + o->size <= offset) lo = mid + 1;
        else                               hi = mid;
    }
    return lo;
}

const IRObject *ir_object_at(const IRFunc *fn, int offset)
{
    int i = find_object(fn, offset);
    if (i == fn->object_count || fn->objects[i].offset > offset) return NULL;
    return &fn->objects[i];
}

void ir_add_object(IRFunc *fn, int offset, int size)
{
    if (size <= 0) return;

    /* Objects never overlap: one that shares bytes with others joins them */
    int first = find_object(fn, offset), last = first;
    int start = offset, end = offset + size;
    while (last < fn->object_count && fn->objects[last].offset < end) {
        const IRObject *o = &fn->objects[last++];
        start = AXIS_MIN(start, o->offset);
        end   = AXIS_MAX(end, o->offset + o->size);
    }

    if (first == last && fn->object_count == fn->object_cap) {
        fn->object_cap = fn->object_cap ? fn->object_cap * 2 : 16;
        fn->objects = (IRObject *)xrealloc(fn->objects,
                          (size_t)fn->object_cap * sizeof(IRObject));
    }
    memmove(&fn->objects[first + 1], &fn->objects[last],
            (size_t)(fn->object_count - last) * sizeof(IRObject));
    fn->objects[first] = (IRObject){ start, end - start };
    fn->object_count += 1 - (last - first);
}

void ir_shrink_frame(IRFunc *fn)
{
    int  *offset = (int *)xcalloc((size_t)fn->object_count + 1, sizeof(int));
    int  *order  = (int *)xmalloc(((size_t)fn->object_count + 1) * sizeof(int));
    bool *used   = (bool *)xcalloc((size_t)fn->object_count + 1, sizeof(bool));
    bool  known  = true;

    for (int i = 0; i < fn->instr_count && known; i++) {
        const IRInstr *ins = &fn->instrs[i];
        const IROper *ops[] = { &ins->dest, &ins->src1, &ins->src2 };
        for (int k = 0; k < 3; k++) {
            if (ops[k]->kind != OPER_STACK) continue;
            int o = find_object(fn, ops[k]->stack_off);
            if (o == fn->object_count || fn->objects[o].offset > ops[k]->stack_off)
                known = false;
            else
                used[o] = true;
        }
    }

    /* Small objects come last, that is where addresses need the fewest bytes */
    int size = 0, limit = INT32_MAX, placed = 0;
    while (known && limit > 0) {
        int next = 0;
        for (int o = 0; o < fn->object_count; o++) {
            int s = fn->objects[o].size, align = 8;
            if (!used[o]) continue;
            if (s < limit) next = AXIS_MAX(next, s);
            if (s != limit) continue;
            while (align > s) align /= 2;
            offset[o] = size = AXIS_ALIGN(size + s, align);
            order[placed++] = o;
        }
        limit = next;
    }

    for (int i = 0; i < fn->instr_count && known; i++) {
        IRInstr *ins = &fn->instrs[i];
        IROper *ops[] = { &ins->dest, &ins->src1, &ins->src2 };
        for (int k = 0; k < 3; k++) {
            if (ops[k]->kind != OPER_STACK) continue;
            int o = find_object(fn, ops[k]->stack_off);
            ops[k]->stack_off += -offset[o] - fn->objects[o].offset;
        }
    }
    for (int p = 0; p < fn->param_count && known; p++) {
        int o = find_object(fn, fn->param_info[p].offset);
        bool is_used = o < fn->object_count && used[o] &&
                       fn->objects[o].offset <= fn->param_info[p].offset;
        /* Nothing is at offset 0 */
        fn->param_info[p].offset = is_used
            ? fn->param_info[p].offset - offset[o] - fn->objects[o].offset : 0;
    }
    if (known) {
        IRObject *objects = (IRObject *)xmalloc(((size_t)placed + 1) * sizeof(IRObject));
        for (int k = 0; k < placed; k++)        /* the last one is the lowest */
            objects[placed - 1 - k] =
                (IRObject){ -offset[order[k]], fn->objects[order[k]].size };
        free(fn->objects);
        fn->objects      = objects;
        fn->object_count = placed;
        fn->object_cap   = placed + 1;
        fn->stack_size   = AXIS_ALIGN(size, 8);
    }
    free(offset);
    free(order);
    free(used);
}

void ir_append_objects(IRFunc *to, const IRFunc *from, int shift)
{
    for (int i = 0; i < from->object_count; i++)
        ir_add_object(to, from->objects[i].offset - shift, from->objects[i].size);
}

/* ── Functions by name ────────────────────────────────────── */

static uint32_t hash_name(const char *s)
{
    uint32_t h = 2166136261u;       /* FNV-1a */
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

/* The place of a name in the hash table, or where it belongs */
static int *find_name(const FuncNames *names, const IRProgram *ir, const char *name)
{
    uint32_t mask = (uint32_t)names->cap - 1;
    uint32_t i = hash_name(name) & mask;
    while (names->slots[i] >= 0) {
        const char *other = ir->funcs[names->slots[i]].name;
        if (other == name || strcmp(other, name) == 0) break;
        i = (i + 1) & mask;
    }
    return &names->slots[i];
}

void ir_name_funcs(FuncNames *names, const IRProgram *ir)
{
    names->cap = 16;
    while (names->cap < ir->func_count * 2) names->cap *= 2;
    names->slots = (int *)xmalloc((size_t)names->cap * sizeof(int));
    for (int i = 0; i < names->cap; i++) names->slots[i] = -1;
    for (int f = 0; f < ir->func_count; f++)
        *find_name(names, ir, ir->funcs[f].name) = f;
}

void ir_free_names(FuncNames *names)
{
    free(names->slots);
    *names = (FuncNames){ 0 };
}

int ir_find_func(const FuncNames *names, const IRProgram *ir, const char *name)
{
    return *find_name(names, ir, name);
}
