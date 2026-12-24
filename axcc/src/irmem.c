/*
 * irmem.c – Which bytes of the stack frame belong together.
 *
 * Every variable, parameter and hidden slot is one object.  An address that is
 * calculated from an object never leaves it, because an array index outside of
 * the array is not valid.  So an access to one object cannot touch another.
 */

#include "axis_ir.h"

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

void ir_append_objects(IRFunc *to, const IRFunc *from, int shift)
{
    for (int i = 0; i < from->object_count; i++)
        ir_add_object(to, from->objects[i].offset - shift, from->objects[i].size);
}
