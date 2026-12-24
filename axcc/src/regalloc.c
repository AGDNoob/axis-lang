/*
 * regalloc.c – Register allocation.
 *
 *  1. Liveness: the ranges of instructions in which each temp holds a value
 *     that is still needed.  A temp may have several, with gaps in between.
 *  2. Coalescing: temps connected by a move share a register if their ranges
 *     do not overlap, which makes the move disappear.
 *  3. Assignment: large classes of temps first.  If no register is free, a
 *     class may push out others that are used less often for their length.
 *     Whatever ends up without a register lives on the stack.
 *
 * Positions: every instruction has four of them.  Operands are read at the
 * first, other registers are overwritten at the second and the result is
 * written at the third.  So a result may take over the register of an operand
 * that is not needed any more.  Position 2 stands for the function entry.
 */
#include "axis_regalloc.h"

#define POS(i)     (((i) + 1) * 4)
#define POS_CLOBBER 1
#define POS_DEST    2
#define POS_ENTRY   POS_DEST

typedef struct LiveRange {
    int               from, to;     /* positions, 'to' not included */
    struct LiveRange *next;
} LiveRange;

/* A wish for a register: a certain one, or the same as another class */
typedef struct Hint {
    int          reg;
    int          other;             /* class, or -1 */
    double       weight;
    struct Hint *next;
} Hint;

struct LiveClass {
    LiveRange *ranges;              /* sorted; NULL = temp is never used */
    Hint      *hints;
    double     cost;                /* memory accesses without a register */
    double     density;             /* cost by length */
    int        length;
    int        reg;
};

/* One range in which a register is taken */
typedef struct {
    int from, to;
    int owner;                      /* class, or -1 for the instruction */
    int except;                     /* class that the instruction may share */
} Busy;

struct BusyList {
    Busy *items;
    int   count, cap;
};

/* ═════════════════════════════════════════════════════════════
 * Control flow
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    int    first, last;             /* instructions, 'last' not included */
    int    succ, succ_count;        /* index into Flow.succs */
    int    pred, pred_count;        /* index into Flow.preds */
    double freq;                    /* how often it runs, estimated */
} Block;

typedef struct {
    Block *blocks;
    int    count;
    int   *succs, *preds;
    int   *block_of;                /* instruction -> block */
} Flow;

static bool ends_block(IROpcode op)
{
    return op == IR_JMP || op == IR_JZ || op == IR_JNZ || op == IR_RET ||
           op == IR_RET_VOID;
}

static void build_flow(Flow *flow, const IRFunc *fn, Arena *arena)
{
    int n = fn->instr_count;
    flow->block_of = arena_alloc(arena, (size_t)(n + 1) * sizeof(int));

    int count = 0, max_label = -1;
    for (int i = 0; i < n; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (i == 0 || ins->op == IR_LABEL || ends_block(ins[-1].op)) count++;
        if (ins->op == IR_LABEL)
            max_label = AXIS_MAX(max_label, ins->dest.label_id);
    }
    flow->count  = count;
    flow->blocks = arena_alloc(arena, (size_t)(count + 1) * sizeof(Block));
    int *label_block = arena_alloc(arena, (size_t)(max_label + 1) * sizeof(int));

    int b = -1;
    for (int i = 0; i < n; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (i == 0 || ins->op == IR_LABEL || ends_block(ins[-1].op))
            flow->blocks[++b].first = i;
        flow->blocks[b].last = i + 1;
        flow->block_of[i] = b;
        if (ins->op == IR_LABEL) label_block[ins->dest.label_id] = b;
    }

    flow->succs = arena_alloc(arena, (size_t)count * 2 * sizeof(int));
    flow->preds = arena_alloc(arena, (size_t)count * 2 * sizeof(int));
    int edges = 0;
    for (b = 0; b < count; b++) {
        Block *bl = &flow->blocks[b];
        const IRInstr *end = &fn->instrs[bl->last - 1];
        bl->succ = edges;
        if (end->op == IR_JMP || end->op == IR_JZ || end->op == IR_JNZ)
            flow->succs[edges++] = label_block[end->dest.label_id];
        if (end->op != IR_JMP && end->op != IR_RET && end->op != IR_RET_VOID &&
            b + 1 < count)
            flow->succs[edges++] = b + 1;
        bl->succ_count = edges - bl->succ;
        for (int e = bl->succ; e < edges; e++)
            flow->blocks[flow->succs[e]].pred_count++;
    }
    int start = 0;
    for (b = 0; b < count; b++) {
        flow->blocks[b].pred = start;
        start += flow->blocks[b].pred_count;
        flow->blocks[b].pred_count = 0;
    }
    for (b = 0; b < count; b++)
        for (int e = 0; e < flow->blocks[b].succ_count; e++) {
            Block *to = &flow->blocks[flow->succs[flow->blocks[b].succ + e]];
            flow->preds[to->pred + to->pred_count++] = b;
        }
}

/* Estimate how often every block runs: ten times as often for each loop
 * around it.  A loop is found by a jump back to a block that is still on the
 * path of the depth-first search. */
static void estimate_frequency(Flow *flow, Arena *arena)
{
    int n = flow->count;
    for (int b = 0; b < n; b++) flow->blocks[b].freq = 1;
    if (n == 0) return;

    enum { NEW, ON_PATH, DONE };
    uint8_t *state  = arena_alloc(arena, (size_t)n);
    int     *stack  = arena_alloc(arena, (size_t)n * sizeof(int));
    int     *next   = arena_alloc(arena, (size_t)n * sizeof(int));
    int     *latch  = arena_alloc(arena, (size_t)n * sizeof(int));
    int     *in     = arena_alloc(arena, (size_t)n * sizeof(int));
    int     *others = arena_alloc(arena, (size_t)n * sizeof(int));

    /* latch[b]: last block found that jumps back to b, others: the one before
     * (both plus one, 0 = none).  A block jumps back to one place at most in
     * code from AXIS; for the estimate, one of two is good enough. */
    int depth = 0;
    stack[depth++] = 0;
    state[0] = ON_PATH;
    while (depth > 0) {
        int b = stack[depth - 1];
        Block *bl = &flow->blocks[b];
        if (next[b] == bl->succ_count) {
            state[b] = DONE;
            depth--;
            continue;
        }
        int s = flow->succs[bl->succ + next[b]++];
        if (state[s] == NEW) {
            state[s] = ON_PATH;
            stack[depth++] = s;
        } else if (state[s] == ON_PATH) {
            others[b] = latch[s];
            latch[s]  = b + 1;
        }
    }

    for (int head = 0; head < n; head++) {
        if (!latch[head]) continue;
        depth = 0;
        in[head] = head + 1;
        flow->blocks[head].freq *= 10;
        for (int l = latch[head]; l; l = others[l - 1])
            if (in[l - 1] != head + 1) {
                in[l - 1] = head + 1;
                stack[depth++] = l - 1;
            }
        while (depth > 0) {
            Block *bl = &flow->blocks[stack[--depth]];
            if (bl->freq < 1e9) bl->freq *= 10;
            for (int e = 0; e < bl->pred_count; e++) {
                int p = flow->preds[bl->pred + e];
                if (in[p] == head + 1 || state[p] == NEW) continue;
                in[p] = head + 1;
                stack[depth++] = p;
            }
        }
    }
}

/* ═════════════════════════════════════════════════════════════
 * Liveness
 * ═════════════════════════════════════════════════════════════ */

/* The temps that instruction i reads itself, without the parts it includes */
static int temps_read(const IRInstr *ins, const InstrInfo *info, int out[3])
{
    int n = 0;
    if (ins->src1.kind == OPER_TEMP && !(info->drop & DROP_SRC1))
        out[n++] = ins->src1.temp_id;
    if (ins->src2.kind == OPER_TEMP && !(info->drop & DROP_SRC2))
        out[n++] = ins->src2.temp_id;
    if (ins->dest.kind == OPER_TEMP && ir_reads_dest(ins->op))
        out[n++] = ins->dest.temp_id;
    return n;
}

static int temp_written(const IRInstr *ins, const InstrInfo *info)
{
    if (ins->dest.kind != OPER_TEMP || (info->drop & DROP_DEST)) return -1;
    if (ir_reads_dest(ins->op) && ins->op != IR_CMOV) return -1;
    return ins->dest.temp_id;
}

/* Which temps are needed after which blocks?  Most temps never leave their
 * block; only the others get a number and a bit for every block. */
typedef struct {
    int       count;
    int      *temps;                /* number -> temp */
    uint64_t *live_out;             /* 'words' words per block */
    int       words;
} Crossing;

static void find_crossing(Crossing *cr, const RegAlloc *ra, const Flow *flow,
                          Arena *arena)
{
    const IRFunc *fn = ra->fn;
    int   tc      = fn->temp_count;
    int  *seen    = arena_alloc(arena, (size_t)tc * sizeof(int));
    int  *number  = arena_alloc(arena, (size_t)tc * sizeof(int));
    int  *def_n   = arena_alloc(arena, (size_t)tc * sizeof(int));
    int   n_uses  = 0, cap = 256;
    int (*uses)[2] = xmalloc((size_t)cap * sizeof *uses);
    cr->temps = arena_alloc(arena, (size_t)tc * sizeof(int));
    cr->count = 0;

    /* Uses of a value from another block; seen[t] - 1 = last block that has
     * already written or read t */
    for (int b = 0; b < flow->count; b++) {
        for (int i = flow->blocks[b].first; i < flow->blocks[b].last; i++) {
            if (ra->info[i].at < 0) continue;
            int p = ra->info[i].at == i ? i : -1;
            for (; p >= 0; p = ra->info[p].next_part) {
                int r[3], n = temps_read(&fn->instrs[p], &ra->info[p], r);
                for (int k = 0; k < n; k++) {
                    if (seen[r[k]] == b + 1) continue;
                    seen[r[k]] = b + 1;
                    if (!number[r[k]]) {
                        cr->temps[cr->count++] = r[k];
                        number[r[k]] = cr->count;
                    }
                    if (n_uses == cap)
                        uses = xrealloc(uses, (size_t)(cap *= 2) * sizeof *uses);
                    uses[n_uses][0]   = number[r[k]] - 1;
                    uses[n_uses++][1] = b;
                }
            }
            int w = temp_written(&fn->instrs[i], &ra->info[i]);
            if (w >= 0) seen[w] = b + 1;
        }
    }

    /* Sort the uses and the blocks with a definition by temp */
    int *use_start = arena_alloc(arena, (size_t)(cr->count + 1) * sizeof(int));
    int *def_start = arena_alloc(arena, (size_t)(cr->count + 1) * sizeof(int));
    int *use_block = arena_alloc(arena, (size_t)(n_uses + 1) * sizeof(int));
    for (int u = 0; u < n_uses; u++) use_start[uses[u][0] + 1]++;
    for (int i = 0; i < fn->instr_count; i++) {
        int w = ra->info[i].at < 0 ? -1 : temp_written(&fn->instrs[i], &ra->info[i]);
        if (w >= 0 && number[w]) def_start[number[w]]++;
    }
    for (int g = 0; g < cr->count; g++) {
        use_start[g + 1] += use_start[g];
        def_start[g + 1] += def_start[g];
        def_n[g] = 0;
    }
    int *def_block = arena_alloc(arena, (size_t)(def_start[cr->count] + 1) *
                                        sizeof(int));
    for (int u = n_uses - 1; u >= 0; u--) {
        int g = uses[u][0];
        use_block[use_start[g] + def_n[g]++] = uses[u][1];
    }
    free(uses);
    for (int g = 0; g < cr->count; g++) def_n[g] = 0;
    for (int i = 0; i < fn->instr_count; i++) {
        int w = ra->info[i].at < 0 ? -1 : temp_written(&fn->instrs[i], &ra->info[i]);
        if (w < 0 || !number[w]) continue;
        int g = number[w] - 1;
        def_block[def_start[g] + def_n[g]++] = flow->block_of[i];
    }

    /* Walk backwards from every use until the definitions */
    cr->words    = (cr->count + 63) / 64;
    cr->live_out = arena_alloc(arena, (size_t)flow->count * (size_t)cr->words *
                                      sizeof(uint64_t));
    int *in    = arena_alloc(arena, (size_t)flow->count * sizeof(int));
    int *def   = arena_alloc(arena, (size_t)flow->count * sizeof(int));
    int *stack = arena_alloc(arena, (size_t)flow->count * sizeof(int));
    for (int g = 0; g < cr->count; g++) {
        for (int d = def_start[g]; d < def_start[g + 1]; d++)
            def[def_block[d]] = g + 1;
        int depth = 0;
        for (int u = use_start[g]; u < use_start[g + 1]; u++) {
            in[use_block[u]] = g + 1;
            stack[depth++] = use_block[u];
        }
        while (depth > 0) {
            const Block *bl = &flow->blocks[stack[--depth]];
            for (int e = 0; e < bl->pred_count; e++) {
                int p = flow->preds[bl->pred + e];
                cr->live_out[(size_t)p * (size_t)cr->words + (size_t)(g >> 6)] |=
                    (uint64_t)1 << (g & 63);
                if (def[p] == g + 1 || in[p] == g + 1) continue;
                in[p] = g + 1;
                stack[depth++] = p;
            }
        }
    }
}

/* Put a range in front of the others of a temp */
static void add_range(RegAlloc *ra, LiveClass *c, int from, int to)
{
    if (c->ranges && c->ranges->from <= to) {
        c->ranges->from = AXIS_MIN(c->ranges->from, from);
        return;
    }
    LiveRange *r = ARENA_NEW(ra->arena, LiveRange);
    r->from   = from;
    r->to     = to;
    r->next   = c->ranges;
    c->ranges = r;
}

typedef struct {
    int *live;                      /* temps that are needed further down */
    int  count;
    int *index;                     /* temp -> place in 'live' plus one */
    int *end;                       /* temp -> where its current range ends */
} LiveSet;

static void live_add(LiveSet *ls, int t, int end)
{
    if (ls->index[t]) return;
    ls->live[ls->count++] = t;
    ls->index[t] = ls->count;
    ls->end[t]   = end;
}

static void live_remove(LiveSet *ls, int t)
{
    int last = ls->live[--ls->count];
    ls->live[ls->index[t] - 1] = last;
    ls->index[last] = ls->index[t];
    ls->index[t]    = 0;
}

static void read_operands(RegAlloc *ra, LiveSet *ls, int i, int at, double freq)
{
    int r[3], n = temps_read(&ra->fn->instrs[i], &ra->info[i], r);
    for (int k = 0; k < n; k++) {
        live_add(ls, r[k], POS(at) + (ra->info[i].late ? POS_DEST + 1 : 1));
        ra->classes[r[k]].cost += freq;
    }
}

static void build_ranges(RegAlloc *ra, const Flow *flow, const Crossing *cr)
{
    const IRFunc *fn = ra->fn;
    size_t  tc = (size_t)fn->temp_count;
    LiveSet ls = { arena_alloc(ra->arena, (tc + 1) * sizeof(int)), 0,
                   arena_alloc(ra->arena, tc * sizeof(int)),
                   arena_alloc(ra->arena, tc * sizeof(int)) };

    for (int b = flow->count - 1; b >= 0; b--) {
        const Block    *bl  = &flow->blocks[b];
        const uint64_t *out = cr->live_out + (size_t)b * (size_t)cr->words;
        for (int w = 0; w < cr->words; w++)
            for (uint64_t bits = out[w]; bits; bits &= bits - 1)
                live_add(&ls, cr->temps[w * 64 + __builtin_ctzll(bits)],
                         POS(bl->last));

        for (int i = bl->last - 1; i >= bl->first; i--) {
            if (ra->info[i].at < 0) continue;
            int w = temp_written(&fn->instrs[i], &ra->info[i]);
            if (w >= 0) {
                LiveClass *c = &ra->classes[w];
                int from = POS(i) + POS_DEST;
                add_range(ra, c, from, ls.index[w] ? ls.end[w] : from + 1);
                if (ls.index[w]) live_remove(&ls, w);
                c->cost += bl->freq;
            }
            int p = ra->info[i].at == i ? i : -1;
            for (; p >= 0; p = ra->info[p].next_part)
                read_operands(ra, &ls, p, i, bl->freq);
        }

        int start = b == 0 ? POS_ENTRY : POS(bl->first);
        while (ls.count > 0) {
            int t = ls.live[ls.count - 1];
            add_range(ra, &ra->classes[t], start, ls.end[t]);
            live_remove(&ls, t);
        }
    }
}

/* ═════════════════════════════════════════════════════════════
 * Coalescing
 * ═════════════════════════════════════════════════════════════ */

static int find_class(RegAlloc *ra, int t)
{
    while (ra->class_of[t] != t) {
        ra->class_of[t] = ra->class_of[ra->class_of[t]];
        t = ra->class_of[t];
    }
    return t;
}

static bool ranges_overlap(const LiveRange *a, const LiveRange *b)
{
    while (a && b) {
        if (a->to <= b->from)      a = a->next;
        else if (b->to <= a->from) b = b->next;
        else                       return true;
    }
    return false;
}

static LiveRange *merge_ranges(LiveRange *a, LiveRange *b)
{
    LiveRange *first = NULL, **tail = &first;
    while (a || b) {
        LiveRange **from = !b || (a && a->from < b->from) ? &a : &b;
        LiveRange  *r    = *from;
        *from = r->next;
        r->next = NULL;
        *tail = r;
        tail  = &r->next;
    }
    return first;
}

typedef struct {
    int    a, b, order;
    double freq;
} Move;

static int compare_moves(const void *x, const void *y)
{
    const Move *a = x, *b = y;
    if (a->freq != b->freq) return a->freq > b->freq ? -1 : 1;
    return a->order - b->order;
}

static void coalesce(RegAlloc *ra, const Flow *flow)
{
    const IRFunc *fn = ra->fn;
    int   count = 0;
    Move *moves = arena_alloc(ra->arena, (size_t)fn->instr_count * sizeof(Move));
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op != IR_MOV || ra->info[i].at != i ||
            ins->dest.kind != OPER_TEMP || ins->src1.kind != OPER_TEMP)
            continue;
        Move m = { ins->dest.temp_id, ins->src1.temp_id, i,
                   flow->blocks[flow->block_of[i]].freq };
        if (ra->wide[m.a] == ra->wide[m.b]) moves[count++] = m;
    }
    qsort(moves, (size_t)count, sizeof(Move), compare_moves);

    for (int i = 0; i < count; i++) {
        int a = find_class(ra, moves[i].a), b = find_class(ra, moves[i].b);
        if (a == b) continue;
        LiveClass *ca = &ra->classes[a], *cb = &ra->classes[b];
        if (ranges_overlap(ca->ranges, cb->ranges)) continue;
        ca->ranges = merge_ranges(ca->ranges, cb->ranges);
        ca->cost  += cb->cost;
        cb->ranges = NULL;
        ra->class_of[b] = a;
    }
}

/* ═════════════════════════════════════════════════════════════
 * Hints
 * ═════════════════════════════════════════════════════════════ */

static void hint_reg(RegAlloc *ra, const IROper *op, int reg, double weight)
{
    if (op->kind != OPER_TEMP) return;
    LiveClass *c = &ra->classes[find_class(ra, op->temp_id)];
    Hint      *h = ARENA_NEW(ra->arena, Hint);
    h->reg    = reg;
    h->other  = -1;
    h->weight = weight;
    h->next   = c->hints;
    c->hints  = h;
}

static void hint_same(RegAlloc *ra, const IROper *a, const IROper *b,
                      double weight)
{
    if (a->kind != OPER_TEMP || b->kind != OPER_TEMP) return;
    int cls[2] = { find_class(ra, a->temp_id), find_class(ra, b->temp_id) };
    if (cls[0] == cls[1]) return;
    for (int k = 0; k < 2; k++) {
        Hint *h = ARENA_NEW(ra->arena, Hint);
        h->reg    = NO_REG;
        h->other  = cls[1 - k];
        h->weight = weight;
        h->next   = ra->classes[cls[k]].hints;
        ra->classes[cls[k]].hints = h;
    }
}

/* Registers in which instructions expect their operands or put their result */
static void collect_hints(RegAlloc *ra, const Flow *flow)
{
    static const int arg_regs[4] = { RCX, RDX, R8, R9 };
    const IRFunc *fn = ra->fn;

    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ra->info[i].at < 0) continue;
        double f = flow->blocks[flow->block_of[i]].freq;
        switch (ins->op) {
        case IR_ARG:
            if (ins->dest.imm < 4)
                hint_reg(ra, &ins->src1, arg_regs[ins->dest.imm], f);
            break;
        case IR_WRITE:
            hint_reg(ra, &ins->src1, RCX, f);
            break;
        case IR_STR_CONCAT: case IR_STR_EQ:
            hint_reg(ra, &ins->src1, RCX, f);
            hint_reg(ra, &ins->src2, RDX, f);
            hint_reg(ra, &ins->dest, RAX, f);
            break;
        case IR_RET:
            hint_reg(ra, &ins->src1, RAX, f);
            break;
        case IR_CALL: case IR_READ:
            hint_reg(ra, &ins->dest, RAX, f);
            break;
        case IR_DIV: case IR_MOD:
            hint_reg(ra, &ins->src1, RAX, f);
            hint_reg(ra, &ins->src2, RAX, -f);
            hint_reg(ra, &ins->src2, RDX, -f);
            hint_reg(ra, &ins->dest, ins->op == IR_DIV ? RAX : RDX, f);
            break;
        case IR_SHL: case IR_SHR:
            hint_reg(ra, &ins->src2, RCX, f);
            if (ins->src2.kind == OPER_TEMP) hint_reg(ra, &ins->dest, RCX, -f);
            hint_same(ra, &ins->dest, &ins->src1, f);
            break;
        case IR_ADD: case IR_MUL: case IR_BIT_AND: case IR_BIT_OR:
        case IR_BIT_XOR:
            hint_same(ra, &ins->dest, &ins->src2, f / 2);
            hint_same(ra, &ins->dest, &ins->src1, f);
            break;
        case IR_MOV: case IR_SUB: case IR_NEG: case IR_ROL: case IR_SEXT: case IR_ZEXT:
        case IR_TRUNC:
            hint_same(ra, &ins->dest, &ins->src1, f);
            break;
        default:
            break;
        }
    }
    for (int i = 0; i < ra->entry_count; i++) {
        IROper op = { OPER_TEMP, 8, { ra->entry[i].temp } };
        if (ra->entry[i].index < 4)
            hint_reg(ra, &op, arg_regs[ra->entry[i].index], 1);
    }
}

void regalloc_prepare(RegAlloc *ra, const IRFunc *fn, InstrInfo *info,
                      const EntryTemp *entry, int entry_count, Arena *arena)
{
    size_t tc = (size_t)fn->temp_count;
    memset(ra, 0, sizeof *ra);
    ra->fn          = fn;
    ra->info        = info;
    ra->entry       = entry;
    ra->entry_count = entry_count;
    ra->arena       = arena;
    ra->reg         = arena_alloc(arena, tc * sizeof(int));
    ra->slot        = arena_alloc(arena, tc * sizeof(int));
    ra->wide        = arena_alloc(arena, tc * sizeof(bool));
    ra->class_of    = arena_alloc(arena, tc * sizeof(int));
    ra->classes     = arena_alloc(arena, tc * sizeof(LiveClass));
    ra->busy        = arena_alloc(arena, REG_COUNT * sizeof(BusyList));
    for (int t = 0; t < fn->temp_count; t++) ra->class_of[t] = t;

    /* Lists of the instructions that another one includes */
    for (int i = 0; i < fn->instr_count; i++) info[i].next_part = -1;
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        const IROper  *ops[] = { &ins->dest, &ins->src1, &ins->src2 };
        for (int k = 0; k < 3; k++)
            if (ops[k]->kind == OPER_TEMP && ops[k]->size > 4)
                ra->wide[ops[k]->temp_id] = true;
        int at = info[i].at;
        if (at < 0 || at == i) continue;
        info[i].next_part  = info[at].next_part;
        info[at].next_part = i;
    }

    Flow     flow;
    Crossing crossing;
    build_flow(&flow, fn, arena);
    estimate_frequency(&flow, arena);
    find_crossing(&crossing, ra, &flow, arena);
    build_ranges(ra, &flow, &crossing);
    for (int i = 0; i < entry_count; i++) {
        LiveClass *c = &ra->classes[entry[i].temp];
        /* Also a parameter that is not needed arrives in a register */
        if (!c->ranges || c->ranges->from != POS_ENTRY)
            add_range(ra, c, POS_ENTRY, POS_ENTRY + 1);
        c->cost += 1;
    }
    coalesce(ra, &flow);
    collect_hints(ra, &flow);

    for (int t = 0; t < fn->temp_count; t++) {
        LiveClass *c = &ra->classes[t];
        for (LiveRange *r = c->ranges; r; r = r->next)
            c->length += r->to - r->from;
        c->density = c->cost / (c->length + 8);
    }
}

/* ═════════════════════════════════════════════════════════════
 * Assignment
 * ═════════════════════════════════════════════════════════════ */

/* Index of the first range that ends after 'pos' */
static int busy_find(const BusyList *bl, int pos)
{
    int lo = 0, hi = bl->count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (bl->items[mid].to > pos) hi = mid;
        else                         lo = mid + 1;
    }
    return lo;
}

static void busy_reserve(BusyList *bl, int more)
{
    if (bl->count + more <= bl->cap) return;
    bl->cap   = AXIS_MAX(bl->cap * 2, bl->count + more + 16);
    bl->items = xrealloc(bl->items, (size_t)bl->cap * sizeof(Busy));
}

/* Instructions take registers for themselves, for example a call */
static void add_fixed(RegAlloc *ra)
{
    for (int i = 0; i < ra->fn->instr_count; i++) {
        const InstrInfo *info = &ra->info[i];
        const IRInstr   *ins  = &ra->fn->instrs[i];
        if (!info->clobber && !info->reserve) continue;
        /* A shift does not destroy its own count */
        int except = -2;
        if ((ins->op == IR_SHL || ins->op == IR_SHR) &&
            ins->src2.kind == OPER_TEMP)
            except = find_class(ra, ins->src2.temp_id);
        for (int r = 0; r < REG_COUNT; r++) {
            bool reserved = info->reserve & REG_BIT(r);
            if (!reserved && !(info->clobber & REG_BIT(r))) continue;
            BusyList *bl = &ra->busy[r];
            busy_reserve(bl, 1);
            Busy b = { POS(i) + POS_CLOBBER, POS(i) + POS_CLOBBER + 1, -1, except };
            if (reserved) {
                b.from   = POS(i);
                b.to     = POS(i) + POS_DEST + 1;
                b.except = -2;
            }
            bl->items[bl->count++] = b;
        }
    }
}

/* The most often used class that has the register while c needs it: its
 * density, or a negative number if the register is free */
static double busy_density(const RegAlloc *ra, int reg, int c, double limit)
{
    const BusyList *bl = &ra->busy[reg];
    double max = -1;
    for (const LiveRange *r = ra->classes[c].ranges; r; r = r->next)
        for (int k = busy_find(bl, r->from);
             k < bl->count && bl->items[k].from < r->to; k++) {
            const Busy *b = &bl->items[k];
            if (b->owner < 0) {
                if (b->except == c) continue;
                return 1e300;
            }
            max = AXIS_MAX(max, ra->classes[b->owner].density);
            if (max >= limit) return max;
        }
    return max;
}

/* Make room for n ranges at index k */
static void busy_open(BusyList *bl, int k, int n)
{
    busy_reserve(bl, n);
    memmove(&bl->items[k + n], &bl->items[k],
            (size_t)(bl->count - k) * sizeof(Busy));
    bl->count += n;
}

static void busy_insert(RegAlloc *ra, int reg, int c)
{
    BusyList  *bl   = &ra->busy[reg];
    LiveRange *r    = ra->classes[c].ranges;
    int        from = r ? r->from : 0;
    while (r) {
        int k = busy_find(bl, from);
        int limit = k < bl->count ? bl->items[k].from : INT32_MAX;
        if (r->to > limit) {
            /* A shift by this value.  The list must stay free of overlaps, so
             * the range continues after the shift's own entry. */
            int next = bl->items[k].to;
            if (from < limit) {
                busy_open(bl, k, 1);
                bl->items[k] = (Busy){ from, limit, c, -2 };
            }
            from = next;
            if (from >= r->to) {
                r    = r->next;
                from = r ? r->from : 0;
            }
            continue;
        }
        /* Ranges that lie together only move the others once */
        int run = 0;
        for (LiveRange *q = r; q && q->to <= limit; q = q->next) run++;
        busy_open(bl, k, run);
        for (; run > 0; run--, k++) {
            bl->items[k] = (Busy){ from, r->to, c, -2 };
            r    = r->next;
            from = r ? r->from : 0;
        }
    }
}

static void busy_remove(BusyList *bl, int c)
{
    int w = 0;
    for (int k = 0; k < bl->count; k++)
        if (bl->items[k].owner != c) bl->items[w++] = bl->items[k];
    bl->count = w;
}

/* Heap of the classes without a decision, the longest at the top */
typedef struct {
    int *items;
    int  count;
} Queue;

static bool queue_before(const RegAlloc *ra, int a, int b)
{
    int la = ra->classes[a].length, lb = ra->classes[b].length;
    return la != lb ? la > lb : a < b;
}

static void queue_push(const RegAlloc *ra, Queue *q, int c)
{
    int k = q->count++;
    while (k > 0 && queue_before(ra, c, q->items[(k - 1) / 2])) {
        q->items[k] = q->items[(k - 1) / 2];
        k = (k - 1) / 2;
    }
    q->items[k] = c;
}

static int queue_pop(const RegAlloc *ra, Queue *q)
{
    int top = q->items[0], c = q->items[--q->count], k = 0;
    for (;;) {
        int child = k * 2 + 1;
        if (child >= q->count) break;
        if (child + 1 < q->count &&
            queue_before(ra, q->items[child + 1], q->items[child]))
            child++;
        if (!queue_before(ra, q->items[child], c)) break;
        q->items[k] = q->items[child];
        k = child;
    }
    q->items[k] = c;
    return top;
}

/* Registers in the order in which they are tried */
static const int reg_order[] = {
    RAX, RCX, RDX, R8, R9, R10, R11, RBX, RSI, RDI, RBP, R12, R13, R14, R15
};

/* Saving a register at the start and restoring it at the end of a function */
#define SAVE_COST 2

static bool assign_class(RegAlloc *ra, Queue *q, int c)
{
    LiveClass *cl = &ra->classes[c];
    double score[REG_COUNT] = { 0 };
    for (Hint *h = cl->hints; h; h = h->next) {
        int reg = h->other < 0 ? h->reg : ra->classes[find_class(ra, h->other)].reg;
        if (reg != NO_REG) score[reg] += h->weight;
    }

    int    best = NO_REG, evict = NO_REG;
    double best_score = 0, evict_density = cl->density;
    for (int k = 0; k < (int)AXIS_ARRAY_LEN(reg_order); k++) {
        int    r = reg_order[k];
        bool   fresh = (CALLEE_SAVED & REG_BIT(r)) && !(ra->used & REG_BIT(r));
        double s = score[r] - (fresh ? SAVE_COST : 0);
        if (best != NO_REG && s <= best_score) continue;
        double d = busy_density(ra, r, c, evict_density);
        if (d < 0) {
            best = r;
            best_score = s;
        } else if (d < evict_density) {
            evict = r;
            evict_density = d;
        }
    }

    if (best != NO_REG) {
        bool fresh = (CALLEE_SAVED & REG_BIT(best)) &&
                     !(ra->used & REG_BIT(best));
        if (fresh && cl->cost <= SAVE_COST) return false;
    } else if (evict != NO_REG) {
        BusyList *bl = &ra->busy[evict];
        for (LiveRange *r = cl->ranges; r; r = r->next)
            for (int k = busy_find(bl, r->from);
                 k < bl->count && bl->items[k].from < r->to;) {
                int owner = bl->items[k].owner;
                if (owner < 0) { k++; continue; }
                busy_remove(bl, owner);
                ra->classes[owner].reg = NO_REG;
                queue_push(ra, q, owner);
                k = busy_find(bl, r->from);
            }
        best = evict;
    } else {
        return false;
    }
    cl->reg   = best;
    ra->used |= REG_BIT(best);
    busy_insert(ra, best, c);
    return true;
}

void regalloc_assign(RegAlloc *ra)
{
    int tc = ra->fn->temp_count;
    for (int r = 0; r < REG_COUNT; r++) ra->busy[r].count = 0;
    ra->used       = 0;
    ra->slot_count = 0;
    add_fixed(ra);

    Queue q = { arena_alloc(ra->arena, (size_t)(tc + 1) * sizeof(int)), 0 };
    for (int t = 0; t < tc; t++) {
        ra->classes[t].reg = NO_REG;
        ra->slot[t]        = -1;
        if (ra->classes[t].ranges) queue_push(ra, &q, t);
    }
    while (q.count > 0) assign_class(ra, &q, queue_pop(ra, &q));

    for (int t = 0; t < tc; t++) {
        int c = find_class(ra, t);
        ra->reg[t] = ra->classes[c].reg;
        if (ra->reg[t] != NO_REG || !ra->classes[c].ranges) continue;
        if (ra->slot[c] < 0) ra->slot[c] = ra->slot_count++;
        ra->slot[t] = ra->slot[c];
    }
}

bool regalloc_is_free(const RegAlloc *ra, int reg, int i, bool whole)
{
    const BusyList *bl = &ra->busy[reg];
    int k = busy_find(bl, POS(i));
    return k == bl->count ||
           bl->items[k].from >= POS(i) + (whole ? POS_DEST + 1 : POS_CLOBBER);
}

void regalloc_free(RegAlloc *ra)
{
    for (int r = 0; r < REG_COUNT; r++) {
        free(ra->busy[r].items);
        ra->busy[r].items = NULL;
    }
}
