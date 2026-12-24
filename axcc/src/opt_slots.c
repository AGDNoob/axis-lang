/*
 * opt_slots.c – Variables, members and elements in temps instead of memory.
 *
 * A temp can live in a register, and SSA form knows everything about its
 * value.  So every part of the stack frame that is only accessed at known
 * places gets a temp.  Copies of whole arrays and fields are taken apart into
 * copies of these parts.
 *
 * What stays in memory: arrays with an index that is not constant, and
 * everything whose address is given to a function that is not inlined.
 */

#include "axis_opt.h"
#include <string.h>
#include <stdlib.h>

/* ═════════════════════════════════════════════════════════════
 * Known addresses
 *
 * An access through a temp that always has the address of the same place in the
 * frame becomes an access to this place.
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    enum { ADDR_UNSET, ADDR_KNOWN, ADDR_UNKNOWN } state;
    int offset;         /* relative to rbp */
    int end;            /* the address is only used for what lies before,
                         * 0 if that is not known */
} Address;

static const Address unknown_address = { ADDR_UNKNOWN, 0, 0 };

static Address moved_address(Address a, int64_t distance)
{
    if (a.state != ADDR_KNOWN) return a;
    if (distance < -(1 << 30) || distance > (1 << 30)) return unknown_address;
    a.offset += (int)distance;
    return a;
}

static Address temp_address(const Address *of, const IROper *op)
{
    return op->kind == OPER_TEMP && op->size == 8 ? of[op->temp_id] : unknown_address;
}

/* The address that an instruction calculates */
static Address result_address(const Address *of, const IRInstr *ins)
{
    switch (ins->op) {
    case IR_LEA:
        if (ins->src2.kind != OPER_NONE) return unknown_address;
        if (ins->src1.kind == OPER_STACK) {
            int at = ins->src1.stack_off;
            Address a = { ADDR_KNOWN, at, ins->extra > 0 ? at + ins->extra : 0 };
            return moved_address(a, ins->disp);
        }
        return moved_address(temp_address(of, &ins->src1), ins->disp);
    case IR_MOV:
        return temp_address(of, &ins->src1);
    case IR_ADD:
        if (ins->src2.kind != OPER_IMM) return unknown_address;
        return moved_address(temp_address(of, &ins->src1), ins->src2.imm);
    default:
        return unknown_address;
    }
}

/* Find the address in every temp.  The first 'loads' instructions are the ones
 * that opt_frame_to_temps has put there, they only count for parameters. */
static Address *find_addresses(const IRFunc *fn, int loads)
{
    Address *of = (Address *)xcalloc((size_t)fn->temp_count + 1, sizeof(Address));
    for (bool changed = true; changed; ) {
        changed = false;
        for (int i = 0; i < fn->instr_count; i++) {
            const IRInstr *ins = &fn->instrs[i];
            if (ins->dest.kind != OPER_TEMP || ins->op == IR_NOP ||
                !ir_defines(ins, ins->dest.temp_id))
                continue;
            if (i < loads) {
                bool is_param = false;
                for (int p = 0; p < fn->param_count; p++)
                    is_param |= fn->param_info[p].offset == ins->src1.stack_off;
                if (!is_param) continue;
            }
            Address *old = &of[ins->dest.temp_id], a = result_address(of, ins);
            if (a.state == ADDR_UNSET || old->state == ADDR_UNKNOWN) continue;
            if (old->state == ADDR_KNOWN && a.state == ADDR_KNOWN &&
                a.offset == old->offset) {
                if (a.end == old->end || old->end == 0) continue;
                a.end = a.end == 0 ? 0 : AXIS_MAX(a.end, old->end);
                if (a.end == old->end) continue;
            } else if (old->state == ADDR_KNOWN) {
                a = unknown_address;
            }
            *old = a;
            changed = true;
        }
    }
    return of;
}

/* Is that inside of the frame? */
static bool in_frame(const IRFunc *fn, int64_t offset, int size)
{
    return offset >= -fn->stack_size && offset + size <= 0;
}

static IROper stack_oper(int offset, int size)
{
    return (IROper){ .kind = OPER_STACK, .size = size, .stack_off = offset };
}

/* Turn the instruction into the load or store of a place in the frame */
static void access_slot(const IRFunc *fn, IRInstr *ins, int64_t offset, IROper value)
{
    int  size = ins->extra & 0xFF ? ins->extra & 0xFF : 8;
    bool load = ins->op == IR_FIELD_LOAD || ins->op == IR_INDEX_LOAD;
    if (!in_frame(fn, offset, size)) return;
    if (load) {
        ins->op    = IR_LOAD_VAR;
        ins->src1  = stack_oper((int)offset, size);
        ins->extra = (ins->extra & 0x100) != 0;
    } else {
        ins->op    = IR_STORE_VAR;
        ins->dest  = stack_oper((int)offset, size);
        ins->src1  = value;
        ins->extra = 0;
    }
    ins->src2  = (IROper){ 0 };
    ins->scale = ins->disp = 0;
}

/* The place in the frame that an operand stands for or points to */
static Address place_of(const Address *of, const IROper *op)
{
    if (op->kind == OPER_STACK) return (Address){ ADDR_KNOWN, op->stack_off, 0 };
    return temp_address(of, op);
}

/* Use the frame directly instead of the address of a place in it */
static bool use_place(const Address *of, IROper *op, int size)
{
    Address a = temp_address(of, op);
    if (a.state != ADDR_KNOWN) return false;
    *op = stack_oper(a.offset, a.end > a.offset ? a.end - a.offset : size);
    return true;
}

static void access_index(const IRFunc *fn, const Address *of, IRInstr *ins,
                         IROper *base, const IROper *index, IROper value)
{
    int size = ins->extra & 0xFF ? ins->extra & 0xFF : 8;
    if (index->kind == OPER_IMM) {
        Address a = place_of(of, base);
        if (a.state == ADDR_KNOWN && index->imm >= 0 && index->imm <= INT32_MAX)
            access_slot(fn, ins, a.offset + ins->disp +
                        index->imm * (ins->scale ? ins->scale : size), value);
    } else {
        use_place(of, base, size);
    }
}

/* Addresses that are not used any more would keep their variables in memory */
static void remove_unused_addresses(IRFunc *fn, const Address *of)
{
    int *uses = opt_count_uses(fn);
    for (bool changed = true; changed; ) {
        changed = false;
        for (int i = fn->instr_count - 1; i >= 0; i--) {
            IRInstr *ins = &fn->instrs[i];
            if (ins->op != IR_LEA && ins->op != IR_MOV && ins->op != IR_ADD) continue;
            if (ins->dest.kind != OPER_TEMP || uses[ins->dest.temp_id] > 0 ||
                of[ins->dest.temp_id].state != ADDR_KNOWN)
                continue;
            if (ins->src1.kind == OPER_TEMP) uses[ins->src1.temp_id]--;
            *ins = (IRInstr){ .op = IR_NOP };
            changed = true;
        }
    }
    free(uses);
}

static void resolve_addresses(IRFunc *fn, int loads)
{
    Address *of = find_addresses(fn, loads);
    for (int i = 0; i < fn->instr_count; i++) {
        IRInstr *ins = &fn->instrs[i];
        Address  a;
        switch (ins->op) {
        case IR_FIELD_LOAD:
            a = place_of(of, &ins->src1);
            if (a.state == ADDR_KNOWN)
                access_slot(fn, ins, a.offset + ins->src2.imm, (IROper){ 0 });
            break;
        case IR_FIELD_STORE:
            a = place_of(of, &ins->dest);
            if (a.state == ADDR_KNOWN)
                access_slot(fn, ins, a.offset + ins->src1.imm, ins->src2);
            break;
        case IR_STORE_IND:
            a = place_of(of, &ins->dest);
            if (a.state == ADDR_KNOWN) access_slot(fn, ins, a.offset, ins->src1);
            break;
        case IR_INDEX_LOAD:
            access_index(fn, of, ins, &ins->src1, &ins->src2, (IROper){ 0 });
            break;
        case IR_INDEX_STORE:
            access_index(fn, of, ins, &ins->dest, &ins->src1, ins->src2);
            break;
        case IR_MEMCPY:
            use_place(of, &ins->dest, 8);
            use_place(of, &ins->src1, 8);
            break;
        case IR_LEA:
            a = temp_address(of, &ins->src1);
            if (a.state != ADDR_KNOWN) break;
            ins->src1  = stack_oper(a.offset, 8);
            ins->extra = a.end > a.offset ? a.end - a.offset : 0;
            break;
        default:
            break;
        }
    }
    remove_unused_addresses(fn, of);
    free(of);
}

/* ═════════════════════════════════════════════════════════════
 * Parts of the frame
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    int  offset, size;
    int  is_unsigned;           /* -1: not loaded so far */
    int  temp_id;
    bool ok;                    /* can be a temp */
} Slot;

typedef struct {
    IRFunc  *fn;
    Slot    *slots;
    int      count, cap;
    int     *slot_at;           /* byte of the frame → its slot, or -1 */
    int     *in_memory;         /* byte of the frame → must stay there?  Before
                                 * sum_ranges: ranges that start or end there */
    bool    *is_read;           /* byte of the frame → needed in memory? */
    IRInstr *out;
    int      out_count, out_cap;
} Frame;

/* Copies of more bytes do not turn into copies of slots.  Between the slots,
 * up to MAX_MOVED bytes are copied with a load and a store for each 8 bytes. */
enum { MAX_COPY = 1024, MAX_COPIED_SLOTS = 24, MAX_MOVED = 64 };

static int byte_index(int offset) { return -1 - offset; }

static Slot *slot_of(const Frame *f, int offset)
{
    int s = f->slot_at[byte_index(offset)];
    return s < 0 ? NULL : &f->slots[s];
}

/* The slot that starts exactly at the offset, if it becomes a temp */
static Slot *temp_at(const Frame *f, int offset)
{
    Slot *s = slot_of(f, offset);
    return s && s->ok && s->offset == offset ? s : NULL;
}

/* Everything from offset on that belongs to the same variable, or 'extent'
 * bytes if that is known, has to stay in memory */
static bool keep_in_memory(Frame *f, int offset, int extent)
{
    int start = offset, end = offset + extent;
    if (extent <= 0) {
        const IRObject *o = ir_object_at(f->fn, offset);
        if (!o) return false;
        start = o->offset;
        end   = o->offset + o->size;
    }
    start = AXIS_MAX(start, -f->fn->stack_size);
    end   = AXIS_MIN(end, 0);
    if (start >= end) return true;
    f->in_memory[byte_index(end - 1)]++;
    f->in_memory[byte_index(start) + 1]--;
    return true;
}

/* A large array can have many accesses, so its bytes are only marked once */
static void sum_ranges(Frame *f)
{
    for (int b = 1; b < f->fn->stack_size; b++) f->in_memory[b] += f->in_memory[b - 1];
}

/* The slot with this offset and size.  Slots that overlap in another way
 * cannot be temps. */
static Slot *add_slot(Frame *f, int offset, int size)
{
    Slot *same = slot_of(f, offset);
    if (same && same->offset == offset && same->size == size) return same;

    if (f->count == f->cap) {
        f->cap   = f->cap * 2 + 32;
        f->slots = (Slot *)xrealloc(f->slots, (size_t)f->cap * sizeof(Slot));
    }
    int s = f->count++;
    f->slots[s] = (Slot){ offset, size, -1, -1, true };
    for (int b = offset; b < offset + size; b++) {
        int *at = &f->slot_at[byte_index(b)];
        if (*at >= 0) f->slots[*at].ok = f->slots[s].ok = false;
        else          *at = s;
    }
    return &f->slots[s];
}

/* Small types are extended in a register, always in the same way */
static bool set_sign(Slot *s, int is_unsigned)
{
    if (s->size >= 4 || is_unsigned < 0 || s->is_unsigned == is_unsigned) return false;
    if (s->is_unsigned >= 0) {
        bool was_ok = s->ok;
        s->ok = false;
        return was_ok;
    }
    s->is_unsigned = is_unsigned;
    return true;
}

/* Collect all slots that are loaded and stored.  Returns false if nothing is
 * known about some access. */
static bool find_slots(Frame *f)
{
    const IRFunc *fn = f->fn;
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_NOP) continue;
        if (ins->op == IR_LOAD_VAR && ins->src1.kind == OPER_STACK) {
            Slot *s = add_slot(f, ins->src1.stack_off, ins->src1.size);
            set_sign(s, ins->extra != 0);
            if (ins->dest.size != ins->src1.size) s->ok = false;
            continue;
        }
        if (ins->op == IR_STORE_VAR && ins->dest.kind == OPER_STACK &&
            ins->src1.kind != OPER_STACK) {
            Slot *s = add_slot(f, ins->dest.stack_off, ins->dest.size);
            if (ins->extra) set_sign(s, ins->extra == IR_IS_UNSIGNED);
            if (ins->src1.kind != OPER_IMM &&
                (ins->src1.kind != OPER_TEMP || ins->src1.size < ins->dest.size))
                s->ok = false;
            continue;
        }
        const IROper *ops[] = { &ins->dest, &ins->src1, &ins->src2 };
        for (int k = 0; k < 3; k++) {
            if (ops[k]->kind != OPER_STACK) continue;
            int extent = ops[k]->size;
            if (ins->op == IR_MEMCPY) {
                if (ins->src2.imm <= MAX_COPY) continue;
                extent = (int)ins->src2.imm;
            } else if (ins->op == IR_LEA) {
                extent = ins->extra;
            } else if (ins->op == IR_INDEX_LOAD || ins->op == IR_INDEX_STORE) {
                if (extent <= (ins->extra & 0xFF)) extent = 0;
            }
            if (!keep_in_memory(f, ops[k]->stack_off, extent)) return false;
        }
    }
    sum_ranges(f);
    return true;
}

/* A copy of [from, from + size) to [to, ...): what is a slot on one side has to
 * be one on the other side, too.  Returns true if that changed something. */
static bool mirror_slots(Frame *f, int from, int to, int size)
{
    bool changed = false;
    for (int x = 0; x < size; ) {
        Slot *s = slot_of(f, from + x);
        if (!s || !s->ok) { x++; continue; }
        int at = to + s->offset - from;
        if (s->offset < from || s->offset + s->size > from + size) {
            s->ok = false;                      /* only a part is copied */
            changed = true;
            x++;
            continue;
        }
        x = s->offset + s->size - from;

        Slot *other = slot_of(f, at);
        bool  is_new = true, in_memory = false;
        if (!other || other->offset != at || other->size != s->size) {
            for (int b = at; b < at + s->size; b++) {
                other = slot_of(f, b);
                in_memory |= f->in_memory[byte_index(b)] > 0;
                if (!other) continue;
                is_new = false;                 /* divided in another way there */
                changed |= other->ok;
                other->ok = false;
            }
            if (in_memory || !is_new) continue;
            int index = (int)(s - f->slots);
            other = add_slot(f, at, s->size);
            s = &f->slots[index];               /* add_slot may move them */
            changed = true;
        }
        if (!other->ok) continue;
        changed |= set_sign(other, s->is_unsigned);
        changed |= set_sign(s, other->is_unsigned);
    }
    return changed;
}

/* Slots that a copy only touches in part, or too many of them */
static bool check_copied(Frame *f, int start, int size)
{
    bool changed = false;
    int  found = 0;
    for (int x = 0; x < size; ) {
        Slot *s = slot_of(f, start + x);
        if (!s || !s->ok) { x++; continue; }
        if (s->offset < start || s->offset + s->size > start + size) {
            s->ok = false;
            changed = true;
        }
        found++;
        x = s->offset + s->size - start;
    }
    for (int x = 0; found > MAX_COPIED_SLOTS && x < size; x++) {
        Slot *s = slot_of(f, start + x);
        if (s && s->ok) { s->ok = false; changed = true; }
    }
    return changed;
}

/* Decide which slots become temps */
static void choose_slots(Frame *f)
{
    const IRFunc *fn = f->fn;
    for (int s = 0; s < f->count; s++)
        for (int b = f->slots[s].offset; b < f->slots[s].offset + f->slots[s].size; b++)
            if (f->in_memory[byte_index(b)] > 0) f->slots[s].ok = false;

    for (bool changed = true; changed; ) {
        changed = false;
        for (int i = 0; i < fn->instr_count; i++) {
            const IRInstr *ins = &fn->instrs[i];
            if (ins->op != IR_MEMCPY || ins->src2.imm > MAX_COPY) continue;
            int  size = (int)ins->src2.imm;
            bool to = ins->dest.kind == OPER_STACK, from = ins->src1.kind == OPER_STACK;
            if (to && from) {
                changed |= mirror_slots(f, ins->src1.stack_off, ins->dest.stack_off, size);
                changed |= mirror_slots(f, ins->dest.stack_off, ins->src1.stack_off, size);
            }
            if (to)   changed |= check_copied(f, ins->dest.stack_off, size);
            if (from) changed |= check_copied(f, ins->src1.stack_off, size);
        }
    }
}

/* Find the bytes whose copy in memory can be read.  Members that nobody uses
 * would otherwise be copied along with the ones in temps. */
static void find_read_bytes(Frame *f)
{
    const IRFunc *fn = f->fn;
    for (int b = 0; b < fn->stack_size; b++) {
        int s = f->slot_at[b];
        f->is_read[b] = f->in_memory[b] > 0 || (s >= 0 && !f->slots[s].ok);
    }
    for (bool changed = true; changed; ) {
        changed = false;
        for (int i = fn->instr_count - 1; i >= 0; i--) {
            const IRInstr *ins = &fn->instrs[i];
            if (ins->op != IR_MEMCPY || ins->src1.kind != OPER_STACK) continue;
            for (int x = 0; x < ins->src2.imm; x++) {
                int from = byte_index(ins->src1.stack_off + x);
                if (f->is_read[from]) continue;
                if (ins->dest.kind == OPER_STACK) {
                    int to = byte_index(ins->dest.stack_off + x), s = f->slot_at[to];
                    /* A temp there needs the value from memory here */
                    if (!f->is_read[to] && !(s >= 0 && f->slots[s].ok)) continue;
                }
                f->is_read[from] = changed = true;
            }
        }
    }
}

/* ═════════════════════════════════════════════════════════════
 * New instructions
 * ═════════════════════════════════════════════════════════════ */

static void add(Frame *f, IRInstr ins)
{
    if (f->out_count == f->out_cap) {
        f->out_cap = f->out_cap * 2 + 64;
        f->out = (IRInstr *)xrealloc(f->out, (size_t)f->out_cap * sizeof(IRInstr));
    }
    f->out[f->out_count++] = ins;
}

static IROper slot_temp(const Slot *s)
{
    return (IROper){ .kind = OPER_TEMP, .size = s->size, .temp_id = s->temp_id };
}

static IROper imm_oper(int64_t v, int size)
{
    return (IROper){ .kind = OPER_IMM, .size = size, .imm = v };
}

/* value = size bytes at place + x, where place is part of the frame or an
 * address in a temp */
static void add_load(Frame *f, IROper value, IROper place, int x, bool is_unsigned,
                     SrcLoc loc)
{
    if (place.kind == OPER_STACK)
        add(f, (IRInstr){ .op = IR_LOAD_VAR, .dest = value, .loc = loc,
                          .src1 = stack_oper(place.stack_off + x, value.size),
                          .extra = is_unsigned });
    else
        add(f, (IRInstr){ .op = IR_FIELD_LOAD, .dest = value, .loc = loc,
                          .src1 = place, .src2 = imm_oper(x, 4),
                          .extra = value.size | (is_unsigned ? 0x100 : 0) });
}

static void add_store(Frame *f, IROper place, int x, IROper value, SrcLoc loc)
{
    if (place.kind == OPER_STACK)
        add(f, (IRInstr){ .op = IR_STORE_VAR, .src1 = value, .loc = loc,
                          .dest = stack_oper(place.stack_off + x, value.size) });
    else
        add(f, (IRInstr){ .op = IR_FIELD_STORE, .dest = place, .loc = loc,
                          .src1 = imm_oper(x, 4), .src2 = value,
                          .extra = value.size });
}

/* Does the copy write a byte at x that is read from there later? */
static bool is_needed(const Frame *f, const IRInstr *copy, int x)
{
    return copy->dest.kind != OPER_STACK ||
           f->is_read[byte_index(copy->dest.stack_off + x)];
}

static IROper moved_place(Frame *f, IROper place, int x, SrcLoc loc)
{
    if (place.kind == OPER_STACK) return stack_oper(place.stack_off + x, 8);
    if (place.kind == OPER_IMM || x == 0) return place;
    IROper moved = { .kind = OPER_TEMP, .size = 8, .temp_id = f->fn->temp_count++ };
    add(f, (IRInstr){ .op = IR_LEA, .dest = moved, .src1 = place, .disp = x,
                      .loc = loc });
    return moved;
}

/* Copy or clear the bytes [x, end), which are in memory on both sides */
static void copy_memory(Frame *f, const IRInstr *copy, int x, int end)
{
    bool clear = copy->src1.kind == OPER_IMM;
    while (x < end) {
        if (!is_needed(f, copy, x)) { x++; continue; }
        int size = 8, rest = 1;
        while (x + rest < end && is_needed(f, copy, x + rest)) rest++;
        if (rest > MAX_MOVED) {
            IRInstr part = *copy;
            part.dest     = moved_place(f, copy->dest, x, copy->loc);
            part.src1     = moved_place(f, copy->src1, x, copy->loc);
            part.src2.imm = rest;
            add(f, part);
            x += rest;
            continue;
        }
        while (size > rest) size /= 2;
        IROper value = imm_oper(0, size);
        if (!clear) {
            value = (IROper){ .kind = OPER_TEMP, .size = size,
                              .temp_id = f->fn->temp_count++ };
            add_load(f, value, copy->src1, x, false, copy->loc);
        }
        add_store(f, copy->dest, x, value, copy->loc);
        x += size;
    }
}

static void add_copy(Frame *f, const IRInstr *copy)
{
    int size = (int)copy->src2.imm;
    if (size > MAX_COPY) { add(f, *copy); return; }

    bool to = copy->dest.kind == OPER_STACK, from = copy->src1.kind == OPER_STACK;
    int  plain = 0;             /* bytes before x without a temp */
    bool split = false, needed = false;
    for (int x = 0; x < size && !split; x++) {
        needed |= is_needed(f, copy, x);
        split = (to && temp_at(f, copy->dest.stack_off + x)) ||
                (from && temp_at(f, copy->src1.stack_off + x));
    }
    if (!split) {
        if (needed) add(f, *copy);
        return;
    }

    for (int x = 0; x < size; ) {
        const Slot *d = to   ? temp_at(f, copy->dest.stack_off + x) : NULL;
        const Slot *s = from ? temp_at(f, copy->src1.stack_off + x) : NULL;
        if (!d && !s) { x++; plain++; continue; }
        copy_memory(f, copy, x - plain, x);
        plain = 0;

        if (d && s)
            add(f, (IRInstr){ .op = IR_MOV, .dest = slot_temp(d),
                              .src1 = slot_temp(s), .loc = copy->loc });
        else if (s)
            add_store(f, copy->dest, x, slot_temp(s), copy->loc);
        else if (copy->src1.kind == OPER_IMM)
            add(f, (IRInstr){ .op = IR_LOAD_IMM, .dest = slot_temp(d),
                              .src1 = imm_oper(0, d->size), .loc = copy->loc });
        else
            add_load(f, slot_temp(d), copy->src1, x, d->is_unsigned > 0, copy->loc);
        x += d ? d->size : s->size;
    }
    copy_memory(f, copy, size - plain, size);
}

/* temp = value, in the size of the temp */
static void add_assignment(Frame *f, const Slot *s, IROper value, SrcLoc loc)
{
    IRInstr ins = { .op = IR_MOV, .dest = slot_temp(s), .src1 = value, .loc = loc };
    bool is_unsigned = s->is_unsigned > 0;
    if (value.kind == OPER_IMM) {
        ins.op = IR_LOAD_IMM;
        ins.src1.imm = ir_canon(value.imm, s->size, is_unsigned);
    } else if (value.size != s->size) {
        ins.op = s->size == 4 ? IR_TRUNC : is_unsigned ? IR_ZEXT : IR_SEXT;
        ins.extra = s->size == 4 ? 0 : s->size;
    }
    add(f, ins);
}

/* Returns how many instructions at the start load the first values, or -1 if
 * there was nothing to do */
static int use_temps(Frame *f, Arena *arena)
{
    IRFunc *fn = f->fn;
    int loads = 0;

    /* The slot of a parameter has its value from the start.  For all other
     * variables this load is never used and removed later on. */
    for (int i = 0; i < f->count; i++) {
        Slot *s = &f->slots[i];
        if (!s->ok) continue;
        s->temp_id = fn->temp_count++;
        add_load(f, slot_temp(s), stack_oper(s->offset, s->size), 0,
                 s->is_unsigned > 0, (SrcLoc){ 0 });
        loads++;
    }
    if (loads == 0) return -1;

    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        const Slot *s;
        if (ins->op == IR_MEMCPY) {
            add_copy(f, ins);
        } else if (ins->op == IR_LOAD_VAR && ins->src1.kind == OPER_STACK &&
                   (s = temp_at(f, ins->src1.stack_off))) {
            add(f, (IRInstr){ .op = IR_MOV, .dest = ins->dest, .src1 = slot_temp(s),
                              .loc = ins->loc });
        } else if (ins->op == IR_STORE_VAR && ins->dest.kind == OPER_STACK &&
                   (s = temp_at(f, ins->dest.stack_off))) {
            add_assignment(f, s, ins->src1, ins->loc);
        } else {
            add(f, *ins);
        }
    }
    ir_set_code(fn, f->out, f->out_count, arena);
    free(f->out);
    return loads;
}

static int frame_to_temps(IRFunc *fn, Arena *arena)
{
    size_t bytes = (size_t)fn->stack_size;
    Frame  f = { .fn = fn };
    f.slot_at   = (int *)xmalloc(bytes * sizeof(int));
    f.in_memory = (int *)xcalloc(bytes + 1, sizeof(int));
    f.is_read   = (bool *)xcalloc(bytes, sizeof(bool));
    memset(f.slot_at, -1, bytes * sizeof(int));

    int loads = -1;
    if (find_slots(&f)) {
        choose_slots(&f);
        find_read_bytes(&f);
        loads = use_temps(&f, arena);
    }
    free(f.slots);
    free(f.slot_at);
    free(f.in_memory);
    free(f.is_read);
    return loads;
}

void opt_frame_to_temps(IRFunc *fn, Arena *arena)
{
    if (fn->instr_count <= 0 || fn->stack_size <= 0) return;

    /* The address that belongs to an "update" parameter is a variable itself.
     * When it is a temp, more accesses have a known place. */
    resolve_addresses(fn, 0);
    int loads = frame_to_temps(fn, arena);
    if (loads < 0) return;
    resolve_addresses(fn, loads);
    frame_to_temps(fn, arena);
}
