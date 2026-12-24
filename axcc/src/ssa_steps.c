/*
 * ssa_steps.c – Simple indices in the innermost loops.
 *
 *     while k < n:                         p = k * 120 + j
 *         ... b[k * 120 + j] ...           while k < n:
 *         k += 1                               ... b[p] ...
 *                                              p += 120
 *                                              k += 1
 *
 * The multiplication becomes an addition.  This is always exact, also if one of
 * the values overflows: both ways are calculated modulo 2^32 (or 2^64).
 *
 *     while k < n:                         row = address of a[i]
 *         ... a[i + k] ...                 while k < n:
 *         k += 1                               ... row[k] ...
 *                                              k += 1
 *
 * What does not change is added to the address once, before the loop.
 */

#include "axis_ssa.h"
#include "axis_opt.h"
#include <stdlib.h>
#include <string.h>

/* No new variables if a loop needs this many registers already */
#define MAX_REGISTERS 10

/* A new instruction for the end of a block */
typedef struct {
    int     block;
    IRInstr ins;
} Added;

typedef struct {
    SSAFunc  *sf;
    IRInstr  *code;
    SSALoops  ls;
    int      *def;          /* temp → its instruction, or -1 */
    int      *uses;         /* temp → how often it is read */
    int      *seen_in;      /* temp → the last loop that was found to use it */
    int      *access;       /* temp → the first access that has it as index */
    int      *accesses;     /* temp → how many of the same place have it */
    int      *address;      /* temp → use this address with ... */
    IROper   *rest;         /* ... this index instead, or -1 */
    Added    *added;
    int       added_count;
} Steps;

static IROper temp(int t, int size)
{
    return (IROper){ .kind = OPER_TEMP, .size = size, .temp_id = t };
}

/* Put dest = x op y at the end of a block.  Calculates it if it is constant. */
static IROper add_instr(Steps *s, int block, IROpcode op, int size, IROper x, IROper y,
                        SrcLoc loc)
{
    IROper dest = temp(s->sf->ssa_temp_count++, size);
    Added  a    = { block, { .op = op, .dest = dest, .src1 = x, .src2 = y, .loc = loc } };
    int64_t r;
    if (x.kind == OPER_IMM && y.kind == OPER_IMM && ir_fold_binary(op, x.imm, y.imm, size, false, &r)) {
        a.ins.op   = IR_LOAD_IMM;
        a.ins.src1 = (IROper){ .kind = OPER_IMM, .size = size, .imm = r };
        a.ins.src2 = (IROper){ 0 };
    }
    s->sf->def_block[dest.temp_id] = block;
    s->added[s->added_count++] = a;
    return dest;
}

/* The constant in a temp, or the temp itself */
static IROper value_of(const Steps *s, IROper op)
{
    int d = op.kind == OPER_TEMP ? s->def[op.temp_id] : -1;
    if (d < 0 || s->code[d].op != IR_LOAD_IMM) return op;
    IROper value = s->code[d].src1;
    value.size = op.size;
    return value;
}

static bool is_outside(const Steps *s, const IROper *op, int l)
{
    return op->kind == OPER_IMM ||
           (op->kind == OPER_TEMP && s->sf->def_block[op->temp_id] >= 0 &&
            !ssa_in_loop(&s->ls, s->sf->def_block[op->temp_id], l));
}

/* The variable of the loop that op is, if it grows by a constant */
static const SSAPhi *find_variable(const Steps *s, const IROper *op, int l, int latch,
                                   int64_t *step)
{
    const SSABlock *header = &s->sf->blocks[s->ls.loops[l].header];
    if (op->kind != OPER_TEMP) return NULL;
    for (int p = 0; p < header->phi_count; p++) {
        const SSAPhi *phi = &header->phis[p];
        if (phi->eliminated || phi->dest != op->temp_id) continue;
        int next = phi->args[phi->arg_blocks[0] == latch ? 0 : 1];
        int d    = next < 0 ? -1 : s->def[next];
        if (d < 0 || s->code[d].op != IR_ADD || s->code[d].dest.size != op->size ||
            s->code[d].src2.kind != OPER_IMM || s->code[d].src1.kind != OPER_TEMP ||
            s->code[d].src1.temp_id != phi->dest)
            return NULL;
        *step = s->code[d].src2.imm;
        return phi;
    }
    return NULL;
}

/* Does the multiplication take more than one cheap instruction? */
static bool is_slow_factor(int64_t c)
{
    uint64_t u = (uint64_t)c;
    return c != 3 && c != 5 && c != 9 && (u & (u - 1)) != 0;
}

/* If the only use of t adds a value from outside of the loop: that instruction */
static int find_addition(const Steps *s, int t, int l, int latch)
{
    const SSALoop *loop = &s->ls.loops[l];
    for (int k = 0; k < loop->block_count && s->uses[t] == 1; k++) {
        const SSABlock *blk = &s->sf->blocks[loop->blocks[k]];
        for (int i = blk->instr_start; i < blk->instr_end; i++) {
            const IRInstr *ins = &s->code[i];
            if (!ir_uses(ins, t)) continue;
            bool first = ins->src1.kind == OPER_TEMP && ins->src1.temp_id == t;
            const IROper *other = first ? &ins->src2 : &ins->src1;
            return ins->op == IR_ADD && other->kind == OPER_TEMP &&
                   ins->dest.size >= 4 && is_outside(s, other, l) &&
                   ssa_dominates(s->sf, loop->blocks[k], latch) ? i : -1;
        }
    }
    return -1;
}

/* How many values have to be kept while the loop runs? */
static int count_registers(Steps *s, int l)
{
    const SSALoop  *loop   = &s->ls.loops[l];
    const SSABlock *header = &s->sf->blocks[loop->header];
    int count = 0;
    for (int p = 0; p < header->phi_count; p++) count += !header->phis[p].eliminated;
    for (int k = 0; k < loop->block_count; k++) {
        const SSABlock *blk = &s->sf->blocks[loop->blocks[k]];
        for (int i = blk->instr_start; i < blk->instr_end; i++) {
            const IRInstr *ins = &s->code[i];
            const IROper  *ops[] = { &ins->src1, &ins->src2, &ins->dest };
            for (int o = 0; ins->op != IR_NOP && o < 2 + ir_reads_dest(ins->op); o++) {
                if (ops[o]->kind != OPER_TEMP || s->seen_in[ops[o]->temp_id] == l ||
                    !is_outside(s, ops[o], l) || value_of(s, *ops[o]).kind == OPER_IMM)
                    continue;
                s->seen_in[ops[o]->temp_id] = l;
                count++;
            }
        }
    }
    return count;
}

/* Replace the multiplication at i, if it multiplies a variable of loop l */
static bool reduce(Steps *s, int i, int l, int latch)
{
    IRInstr *mul = &s->code[i];
    int      size = mul->dest.size, before = s->ls.loops[l].before;
    if (mul->op != IR_MUL || size < 4) return false;

    int64_t step;
    IROper  factor = mul->src2;
    const SSAPhi *phi = find_variable(s, &mul->src1, l, latch, &step);
    if (!phi) {
        factor = mul->src1;
        phi = find_variable(s, &mul->src2, l, latch, &step);
    }
    if (!phi || mul->src1.size != mul->src2.size || factor.size != size) return false;
    factor = value_of(s, factor);
    if (factor.kind == OPER_IMM ? !is_slow_factor(factor.imm)
                                : step != 1 || !is_outside(s, &factor, l))
        return false;

    IROper start = temp(phi->args[phi->arg_blocks[0] == latch ? 1 : 0], size);
    if (start.temp_id < 0) return false;
    start = add_instr(s, before, IR_MUL, size, value_of(s, start), factor, mul->loc);
    IROper by = factor;
    if (factor.kind == OPER_IMM) {
        by.imm = (int64_t)((uint64_t)factor.imm * (uint64_t)step);
        if (size == 4) by.imm = (int32_t)by.imm;
    }

    /* What a value from outside is added to can start with it */
    IRInstr *result = mul;
    int add = find_addition(s, mul->dest.temp_id, l, latch);
    if (add >= 0 && s->code[add].dest.size == size) {
        result = &s->code[add];
        bool   first = result->src1.kind == OPER_TEMP &&
                       result->src1.temp_id == mul->dest.temp_id;
        IROper other = first ? result->src2 : result->src1;
        if (s->added[s->added_count - 1].ins.op == IR_LOAD_IMM)
            start = s->added[--s->added_count].ins.src1;
        start = add_instr(s, before, IR_ADD, size, other, start, result->loc);
    }

    IROper dest = result->dest;
    IROper next = add_instr(s, latch, IR_ADD, size, dest, by, mul->loc);
    SSAPhi *var = ssa_add_phi(s->sf, s->ls.loops[l].header, dest.temp_id);
    var->dest = dest.temp_id;
    for (int a = 0; a < 2; a++)
        var->args[a] = var->arg_blocks[a] == latch ? next.temp_id : start.temp_id;
    s->sf->def_block[dest.temp_id] = s->ls.loops[l].header;
    s->def[dest.temp_id] = -1;
    mul->op = result->op = IR_NOP;
    return true;
}

/* ── Addresses ────────────────────────────────────────────── */

static bool same_operand(const IROper *a, const IROper *b)
{
    if (a->kind != b->kind || a->size != b->size) return false;
    return a->kind == OPER_TEMP ? a->temp_id == b->temp_id
                                : a->kind == OPER_STACK && a->stack_off == b->stack_off;
}

static void find_accesses(Steps *s, const SSABlock *blk)
{
    for (int i = blk->instr_start; i < blk->instr_end; i++) {
        MemAccess at, first;
        if (!mem_access(&s->code[i], &at) || at.index.kind != OPER_TEMP) continue;
        int t = at.index.temp_id;
        if (s->accesses[t]++ == 0) {
            s->access[t] = i;
        } else {
            mem_access(&s->code[s->access[t]], &first);
            if (!same_operand(&at.base, &first.base) || at.scale != first.scale)
                s->accesses[t] = -1;        /* fewer than there are uses */
        }
    }
}

/* Is the instruction the index of accesses, and one part of it does not change
 * in loop l?  Then add that part to the address.  IR_IN_RANGE: the parts are not
 * negative and their sum does not wrap, whenever the access is valid. */
static bool split_index(Steps *s, int i, int l)
{
    IRInstr *add = &s->code[i];
    int      before = s->ls.loops[l].before;
    if (add->op != IR_ADD || add->extra != IR_IN_RANGE || add->src2.kind != OPER_TEMP ||
        add->src1.kind != OPER_TEMP || add->dest.size != 4 || add->src1.size != 4 ||
        add->src2.size != 4)
        return false;
    int t = add->dest.temp_id;
    if (s->accesses[t] == 0 || s->accesses[t] != s->uses[t]) return false;

    bool first = is_outside(s, &add->src1, l);
    if (first == is_outside(s, &add->src2, l)) return false;
    MemAccess at;
    mem_access(&s->code[s->access[t]], &at);
    if (at.base.kind != OPER_STACK && !is_outside(s, &at.base, l)) return false;

    IROper row = add_instr(s, before, IR_LEA, 8, at.base, first ? add->src1 : add->src2,
                           add->loc);
    IRInstr *lea = &s->added[s->added_count - 1].ins;
    lea->scale = at.scale;
    lea->extra = at.base.kind == OPER_STACK ? at.base.size : 0;
    lea->src1.size = 8;
    s->address[t] = row.temp_id;
    s->rest[t]    = first ? add->src2 : add->src1;
    add->op = IR_NOP;
    return true;
}

static void use_addresses(Steps *s, const SSABlock *blk)
{
    for (int i = blk->instr_start; i < blk->instr_end; i++) {
        IRInstr  *ins = &s->code[i];
        MemAccess at;
        if (!mem_access(ins, &at) || at.index.kind != OPER_TEMP ||
            s->address[at.index.temp_id] < 0)
            continue;
        int t = at.index.temp_id;
        *(at.is_store ? &ins->dest : &ins->src1) = temp(s->address[t], 8);
        *(at.is_store ? &ins->src1 : &ins->src2) = s->rest[t];
    }
}

/* ── All together ─────────────────────────────────────────── */

static void visit_loop(Steps *s, int l)
{
    const SSALoop  *loop   = &s->ls.loops[l];
    const SSABlock *header = &s->sf->blocks[loop->header];
    if (loop->has_inner || loop->before < 0 || header->pred_count != 2) return;
    int latch = header->preds[header->preds[0] == loop->before ? 1 : 0];

    int registers = -1;
    for (int k = 0; k < loop->block_count; k++) {
        const SSABlock *blk = &s->sf->blocks[loop->blocks[k]];
        if (!ssa_dominates(s->sf, loop->blocks[k], latch)) continue;
        for (int i = blk->instr_start; i < blk->instr_end; i++) {
            if (s->code[i].op != IR_MUL) continue;
            if (registers < 0) registers = count_registers(s, l);
            if (registers < MAX_REGISTERS) registers += reduce(s, i, l, latch);
        }
    }

    for (int k = 0; k < loop->block_count; k++)
        find_accesses(s, &s->sf->blocks[loop->blocks[k]]);
    for (int k = 0; k < loop->block_count; k++) {
        const SSABlock *blk = &s->sf->blocks[loop->blocks[k]];
        if (!ssa_dominates(s->sf, loop->blocks[k], latch)) continue;
        for (int i = blk->instr_start; i < blk->instr_end; i++) {
            if (s->code[i].op != IR_ADD || s->code[i].extra != IR_IN_RANGE) continue;
            if (registers < 0) registers = count_registers(s, l);
            if (registers < MAX_REGISTERS) registers += split_index(s, i, l);
        }
    }
    for (int k = 0; k < loop->block_count; k++)
        use_addresses(s, &s->sf->blocks[loop->blocks[k]]);
}

/* Write the instructions again, with the new ones before the jumps */
static void write_code(Steps *s)
{
    SSAFunc *sf = s->sf;
    IRFunc  *fn = sf->ir_func;
    int      cap = fn->instr_count + s->added_count + 1, n = 0;
    int     *next  = (int *)xmalloc(((size_t)s->added_count + 1) * sizeof(int));
    int     *first = (int *)xmalloc((size_t)sf->block_count * sizeof(int));
    memset(first, -1, (size_t)sf->block_count * sizeof(int));
    for (int k = s->added_count - 1; k >= 0; k--) {
        next[k] = first[s->added[k].block];
        first[s->added[k].block] = k;
    }

    IRInstr *out = (IRInstr *)arena_alloc(sf->arena, (size_t)cap * sizeof(IRInstr));
    for (int b = 0; b < sf->block_count; b++) {
        SSABlock *blk = &sf->blocks[b];
        int start = n, end = blk->instr_end;
        if (end > blk->instr_start && ir_ends_block(s->code[end - 1].op)) end--;
        if (end > blk->instr_start && end < blk->instr_end && ir_is_cmp(s->code[end - 1].op))
            end--;
        for (int i = blk->instr_start; i < end; i++) out[n++] = s->code[i];
        for (int k = first[b]; k >= 0; k = next[k]) out[n++] = s->added[k].ins;
        for (int i = end; i < blk->instr_end; i++) out[n++] = s->code[i];
        blk->instr_start = start;
        blk->instr_end   = n;
    }
    fn->instrs      = out;
    fn->instr_count = n;
    fn->instr_cap   = cap;
    free(next);
    free(first);
}

void ssa_reduce_steps(SSAFunc *sf)
{
    IRFunc *fn = sf->ir_func;
    int     parts = 0, temps = sf->ssa_temp_count;
    for (int i = 0; i < fn->instr_count; i++)
        parts += fn->instrs[i].op == IR_MUL || fn->instrs[i].op == IR_ADD;
    if (parts == 0) return;

    Steps s = { .sf = sf, .code = fn->instrs };
    ssa_find_loops(&s.ls, sf);
    if (s.ls.count > 0) {
        /* A multiplication needs up to three new temps, an addition one */
        size_t room = (size_t)temps + 3 * (size_t)parts + 1;
        int   *def_block = (int *)arena_alloc(sf->arena, room * sizeof(int));
        memcpy(def_block, sf->def_block, (size_t)temps * sizeof(int));
        sf->def_block = def_block;
        s.added    = (Added *)xmalloc((3 * (size_t)parts + 1) * sizeof(Added));
        s.def      = (int *)xmalloc(room * sizeof(int));
        s.seen_in  = (int *)xmalloc(room * sizeof(int));
        s.address  = (int *)xmalloc(room * sizeof(int));
        s.uses     = (int *)xcalloc(room, sizeof(int));
        s.access   = (int *)xcalloc(room, sizeof(int));
        s.accesses = (int *)xcalloc(room, sizeof(int));
        s.rest     = (IROper *)xcalloc(room, sizeof(IROper));
        memset(s.def, -1, room * sizeof(int));
        memset(s.seen_in, -1, room * sizeof(int));
        memset(s.address, -1, room * sizeof(int));
        for (int i = 0; i < fn->instr_count; i++) {
            const IRInstr *ins = &fn->instrs[i];
            if (ins->op == IR_NOP) continue;
            if (ins->src1.kind == OPER_TEMP) s.uses[ins->src1.temp_id]++;
            if (ins->src2.kind == OPER_TEMP) s.uses[ins->src2.temp_id]++;
            if (ins->dest.kind != OPER_TEMP) continue;
            if (ir_reads_dest(ins->op)) s.uses[ins->dest.temp_id]++;
            else                        s.def[ins->dest.temp_id] = i;
        }
        for (int b = 0; b < sf->block_count; b++)
            for (int p = 0; p < sf->blocks[b].phi_count; p++) {
                const SSAPhi *phi = &sf->blocks[b].phis[p];
                for (int a = 0; a < phi->arg_count && !phi->eliminated; a++)
                    if (phi->args[a] >= 0) s.uses[phi->args[a]]++;
            }

        for (int l = 0; l < s.ls.count; l++) visit_loop(&s, l);
        if (s.added_count > 0) write_code(&s);
        free(s.added);
        free(s.def);
        free(s.uses);
        free(s.seen_in);
        free(s.access);
        free(s.accesses);
        free(s.address);
        free(s.rest);
    }
    ssa_free_loops(&s.ls);
}
