/*
 * opt_elim.c – Remove what nothing needs: results and stores.
 */

#include "axis_opt.h"
#include <limits.h>
#include <string.h>
#include <stdlib.h>

int *opt_count_uses(const IRFunc *fn)
{
    int *uses = (int *)xcalloc((size_t)fn->temp_count + 1, sizeof(int));
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_NOP) continue;
        if (ins->src1.kind == OPER_TEMP) uses[ins->src1.temp_id]++;
        if (ins->src2.kind == OPER_TEMP) uses[ins->src2.temp_id]++;
        if (ins->dest.kind == OPER_TEMP && ir_reads_dest(ins->op))
            uses[ins->dest.temp_id]++;
    }
    return uses;
}

int *opt_count_defs(const IRFunc *fn)
{
    int *defs = (int *)xcalloc((size_t)fn->temp_count + 1, sizeof(int));
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op != IR_NOP && ins->dest.kind == OPER_TEMP &&
            ir_defines(ins, ins->dest.temp_id))
            defs[ins->dest.temp_id]++;
    }
    return defs;
}

/* ═════════════════════════════════════════════════════════════
 * Unused Results
 *
 * Removes calculations whose result nothing reads, and then those that only
 * they needed.
 * ═════════════════════════════════════════════════════════════ */

/* Does the instruction do nothing else than set its dest? */
static bool only_calculates(const IRInstr *ins)
{
    switch (ins->op) {
    case IR_NOP: case IR_LABEL: case IR_JMP: case IR_JZ: case IR_JNZ: case IR_RET:
    case IR_RET_VOID: case IR_ARG: case IR_CALL: case IR_SYSCALL: case IR_READ:
    case IR_WRITE:
        return false;
    default:
        return ins->dest.kind == OPER_TEMP && !ir_writes_memory(ins->op) &&
               !ir_can_trap(ins);
    }
}

void opt_remove_unused(IRFunc *fn)
{
    int *uses  = opt_count_uses(fn);
    int *sets  = (int *)xmalloc(((size_t)fn->temp_count + 1) * sizeof(int));
    int *other = (int *)xmalloc(((size_t)fn->instr_count + 1) * sizeof(int));
    int *list  = (int *)xmalloc(((size_t)fn->instr_count + 1) * sizeof(int));
    int  count = 0;

    /* sets[t] is one instruction that sets t, other[i] the next one after i.
     * The value that IR_CMOV reads from its own dest is no use. */
    memset(sets, -1, ((size_t)fn->temp_count + 1) * sizeof(int));
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (!only_calculates(ins)) continue;
        int t = ins->dest.temp_id;
        other[i] = sets[t];
        sets[t]  = i;
        if (ins->op == IR_CMOV) uses[t]--;
    }
    for (int t = 0; t < fn->temp_count; t++)
        for (int i = sets[t]; i >= 0 && uses[t] == 0; i = other[i]) list[count++] = i;

    while (count > 0) {
        IRInstr *ins = &fn->instrs[list[--count]];
        const IROper *ops[] = { &ins->src1, &ins->src2 };
        for (int k = 0; k < 2; k++) {
            if (ops[k]->kind != OPER_TEMP || ops[k]->temp_id == ins->dest.temp_id) continue;
            int t = ops[k]->temp_id;
            if (--uses[t] > 0) continue;
            for (int i = sets[t]; i >= 0; i = other[i]) list[count++] = i;
        }
        ins->op = IR_NOP;
    }
    free(uses);
    free(sets);
    free(other);
    free(list);
}

/* ═════════════════════════════════════════════════════════════
 * Dead Store Elimination
 *
 * Removes stores and copies
 *   - to parts of the frame that nothing in the function reads
 *   - that are overwritten in the same basic block, or followed by the end
 *     of the function, before anything reads them
 * ═════════════════════════════════════════════════════════════ */

/* A set of bytes: ranges in ascending order that do not touch each other */
typedef struct { int start, end; } ByteRange;
typedef struct {
    ByteRange *ranges;
    int        count, cap;
} ByteSet;

/* The first range that ends at or above byte, or count */
static int find_range(const ByteSet *set, int byte)
{
    int lo = 0, hi = set->count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (set->ranges[mid].end < byte) lo = mid + 1;
        else                             hi = mid;
    }
    return lo;
}

/* Replace the ranges [first, last) by the new ones that are not empty */
static void replace_ranges(ByteSet *set, int first, int last, ByteRange a, ByteRange b)
{
    int added = (a.start < a.end) + (b.start < b.end);
    int count = set->count - (last - first) + added;
    if (count > set->cap) {
        set->cap    = count * 2;
        set->ranges = (ByteRange *)xrealloc(set->ranges,
                                            (size_t)set->cap * sizeof(ByteRange));
    }
    if (count == 0) {           /* there may be no memory yet */
        set->count = 0;
        return;
    }
    memmove(&set->ranges[first + added], &set->ranges[last],
            (size_t)(set->count - last) * sizeof(ByteRange));
    if (a.start < a.end) set->ranges[first++] = a;
    if (b.start < b.end) set->ranges[first] = b;
    set->count = count;
}

static void add_bytes(void *data, int start, int end)
{
    ByteSet *set = (ByteSet *)data;
    int first = find_range(set, start), last = first;
    for (; last < set->count && set->ranges[last].start <= end; last++) {
        start = AXIS_MIN(start, set->ranges[last].start);
        end   = AXIS_MAX(end, set->ranges[last].end);
    }
    replace_ranges(set, first, last, (ByteRange){ start, end }, (ByteRange){ 0, 0 });
}

static void remove_bytes(void *data, int start, int end)
{
    ByteSet *set = (ByteSet *)data;
    ByteRange below = { 0, 0 }, above = { 0, 0 };
    int first = find_range(set, start), last = first;
    for (; last < set->count && set->ranges[last].start < end; last++) {
        ByteRange r = set->ranges[last];
        if (r.start < start) below = (ByteRange){ r.start, start };
        if (r.end > end)     above = (ByteRange){ end, r.end };
    }
    /* A range that ends at start stays as it is */
    if (last > first) replace_ranges(set, first, last, below, above);
}

static bool contains_bytes(const ByteSet *set, ByteRange r)
{
    int i = find_range(set, r.end);
    return i < set->count && set->ranges[i].start <= r.start;
}

static bool contains_any_byte(const ByteSet *set, ByteRange r)
{
    int i = find_range(set, r.start);
    if (i < set->count && set->ranges[i].end == r.start) i++;
    return i < set->count && set->ranges[i].start < r.end;
}

bool opt_dead_store(IRFunc *fn)
{
    if (fn->instr_count == 0) return false;
    MemInfo *mem = mem_analyze(fn);
    bool     any = false;
    ByteSet  read = { 0 };          /* by anything in the function */
    ByteSet  overwritten = { 0 };   /* later in the block, before a read */

    for (int i = 0; i < fn->instr_count; i++)
        mem_visit_reads(mem, &fn->instrs[i], add_bytes, &read);

    for (int i = fn->instr_count - 1; i >= 0; i--) {
        IRInstr *ins = &fn->instrs[i];
        ByteRange r;
        switch (ins->op) {
        case IR_RET: case IR_RET_VOID:      /* the frame ends here */
            add_bytes(&overwritten, INT_MIN, INT_MAX);
            break;
        case IR_LABEL: case IR_JMP: case IR_JZ: case IR_JNZ:
            overwritten.count = 0;
            break;
        default:
            break;
        }
        if (ir_writes_memory(ins->op) && mem_store_range(mem, ins, &r.start, &r.end) &&
            (!contains_any_byte(&read, r) || contains_bytes(&overwritten, r))) {
            ins->op = IR_NOP;
            any = true;
            continue;
        }
        if (mem_exact_store(ins, &r.start, &r.end))
            add_bytes(&overwritten, r.start, r.end);
        mem_visit_reads(mem, ins, remove_bytes, &overwritten);
    }
    free(read.ranges);
    free(overwritten.ranges);
    mem_free(mem);

    int w = 0;
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op != IR_NOP) fn->instrs[w++] = fn->instrs[i];
    fn->instr_count = w;
    return any;
}
