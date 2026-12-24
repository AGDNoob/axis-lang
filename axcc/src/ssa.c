/*
 * ssa.c – SSA Construction and Destruction for the AXIS compiler.
 *
 * Transforms flat three-address-code IR into SSA form:
 *   1. Build basic blocks from linear instruction stream
 *   2. Build CFG (predecessor/successor edges)
 *   3. Compute dominator tree (iterative algorithm)
 *   4. Compute dominance frontiers
 *   5. Insert phi functions (Cytron's algorithm)
 *   6. Rename variables to SSA form (dominator-tree walk)
 *
 * SSA destruction:
 *   1. Deconstruct phi functions into parallel copies
 *   2. Coalesce copies where possible
 *   3. Flatten back to linear IR
 */

#include "axis_ssa.h"
#include "axis_opt.h"
#include <string.h>
#include <stdlib.h>

/* ═════════════════════════════════════════════════════════════
 * Helper: Does this opcode's dest operand represent a USE
 *         (an address being stored *through*) rather than
 *         a definition of a new value?
 *
 * For these opcodes dest holds the base/target address and
 * must be renamed as a USE during SSA construction, NOT as
 * a new definition.
 * ═════════════════════════════════════════════════════════════ */
static bool instr_dest_is_use(IROpcode op)
{
    switch (op) {
    case IR_FIELD_STORE:  /* *(base + off) = val  — dest = base addr   */
    case IR_INDEX_STORE:  /* base[idx] = val      — dest = base addr   */
    case IR_STORE_IND:    /* *ptr = val            — dest = pointer     */
    case IR_MEMCPY:       /* memcpy(dst, src, n)   — dest = dst addr   */
    case IR_CMOV:         /* cmov dest, src1, cond — dest = current val */
        return true;
    default:
        return false;
    }
}

/* ═════════════════════════════════════════════════════════════
 * Helper: Dynamic array operations
 * ═════════════════════════════════════════════════════════════ */

static void int_array_push(int **arr, int *count, int *cap, int val, Arena *arena)
{
    if (*count >= *cap) {
        int new_cap = *cap == 0 ? 4 : *cap * 2;
        int *new_arr = (int *)arena_alloc(arena, (size_t)new_cap * sizeof(int));
        if (*arr && *count > 0) memcpy(new_arr, *arr, (size_t)*count * sizeof(int));
        *arr = new_arr;
        *cap = new_cap;
    }
    (*arr)[(*count)++] = val;
}

static bool int_array_contains(const int *arr, int count, int val)
{
    for (int i = 0; i < count; i++) {
        if (arr[i] == val) return true;
    }
    return false;
}

static void phi_array_push(SSAPhi **arr, int *count, int *cap, SSAPhi phi, Arena *arena)
{
    if (*count >= *cap) {
        int new_cap = *cap == 0 ? 4 : *cap * 2;
        SSAPhi *new_arr = (SSAPhi *)arena_alloc(arena, (size_t)new_cap * sizeof(SSAPhi));
        if (*arr && *count > 0) memcpy(new_arr, *arr, (size_t)*count * sizeof(SSAPhi));
        *arr = new_arr;
        *cap = new_cap;
    }
    (*arr)[(*count)++] = phi;
}

/* ═════════════════════════════════════════════════════════════
 * Step 1: Build Basic Blocks
 *
 * Split the flat instruction array at:
 *   - Function entry (block 0)
 *   - Each IR_LABEL (starts a new block)
 *   - After each terminator (JMP, JZ, JNZ, RET, RET_VOID)
 * ═════════════════════════════════════════════════════════════ */

/* Map label_id → block_id for CFG construction */
typedef struct {
    int *label_to_block;    /* label_id → block index */
    int  max_label;
} LabelMap;

static void build_basic_blocks(SSAFunc *sf)
{
    IRFunc *fn = sf->ir_func;
    if (fn->instr_count == 0) {
        /* Empty function: create a single empty block */
        sf->block_count = 1;
        sf->block_cap = 4;
        sf->blocks = (SSABlock *)arena_alloc(sf->arena,
                                             (size_t)sf->block_cap * sizeof(SSABlock));
        memset(&sf->blocks[0], 0, sizeof(SSABlock));
        sf->blocks[0].id = 0;
        sf->blocks[0].idom = -1;
        sf->blocks[0].instr_start = 0;
        sf->blocks[0].instr_end = 0;
        return;
    }

    /* First pass: find block boundaries.
     * A new block starts at:
     *   - index 0 (entry block)
     *   - every IR_LABEL instruction
     *   - instruction after a terminator */
    int max_blocks = fn->instr_count + 2;
    bool *block_start = (bool *)arena_alloc(sf->arena,
                                            (size_t)max_blocks * sizeof(bool));
    memset(block_start, 0, (size_t)max_blocks * sizeof(bool));

    block_start[0] = true;
    for (int i = 0; i < fn->instr_count; i++) {
        if (fn->instrs[i].op == IR_LABEL) {
            block_start[i] = true;
        }
        if (ir_ends_block(fn->instrs[i].op) && i + 1 < fn->instr_count) {
            block_start[i + 1] = true;
        }
    }

    /* Count blocks and allocate */
    int n_blocks = 0;
    for (int i = 0; i < fn->instr_count; i++) {
        if (block_start[i]) n_blocks++;
    }

    sf->block_cap = n_blocks + 4;
    sf->blocks = (SSABlock *)arena_alloc(sf->arena,
                                         (size_t)sf->block_cap * sizeof(SSABlock));
    memset(sf->blocks, 0, (size_t)sf->block_cap * sizeof(SSABlock));
    sf->block_count = n_blocks;

    /* Second pass: fill in block ranges */
    int blk_idx = -1;
    for (int i = 0; i < fn->instr_count; i++) {
        if (block_start[i]) {
            if (blk_idx >= 0) {
                sf->blocks[blk_idx].instr_end = i;
            }
            blk_idx++;
            sf->blocks[blk_idx].id = blk_idx;
            sf->blocks[blk_idx].instr_start = i;
            sf->blocks[blk_idx].idom = -1;
        }
    }
    if (blk_idx >= 0) {
        sf->blocks[blk_idx].instr_end = fn->instr_count;
    }
}

/* ═════════════════════════════════════════════════════════════
 * Step 2: Build CFG
 *
 * For each block, determine successors based on the last
 * instruction (terminator). Predecessors are the reverse.
 * ═════════════════════════════════════════════════════════════ */

static void build_cfg(SSAFunc *sf)
{
    IRFunc *fn = sf->ir_func;

    /* Build label → block mapping */
    int max_label = 0;
    for (int i = 0; i < fn->instr_count; i++) {
        if (fn->instrs[i].op == IR_LABEL) {
            int lid = fn->instrs[i].dest.label_id;
            if (lid > max_label) max_label = lid;
        }
    }

    int *label_to_block = (int *)arena_alloc(sf->arena,
                                             (size_t)(max_label + 1) * sizeof(int));
    for (int i = 0; i <= max_label; i++) label_to_block[i] = -1;

    for (int b = 0; b < sf->block_count; b++) {
        int start = sf->blocks[b].instr_start;
        if (start < fn->instr_count && fn->instrs[start].op == IR_LABEL) {
            int lid = fn->instrs[start].dest.label_id;
            label_to_block[lid] = b;
        }
    }

    /* Build successor edges */
    for (int b = 0; b < sf->block_count; b++) {
        SSABlock *blk = &sf->blocks[b];
        int last = blk->instr_end - 1;

        if (last < blk->instr_start) continue; /* empty block */

        IRInstr *term = &fn->instrs[last];

        switch (term->op) {
        case IR_JMP: {
            int target = label_to_block[term->dest.label_id];
            if (target >= 0) {
                int_array_push(&blk->succs, &blk->succ_count,
                               &blk->succ_cap, target, sf->arena);
            }
            break;
        }
        case IR_JZ:
        case IR_JNZ: {
            /* Conditional: fall-through + branch target */
            int target = label_to_block[term->dest.label_id];
            if (target >= 0) {
                int_array_push(&blk->succs, &blk->succ_count,
                               &blk->succ_cap, target, sf->arena);
            }
            /* Fall-through to next block */
            if (b + 1 < sf->block_count) {
                int ft = b + 1;
                if (!int_array_contains(blk->succs, blk->succ_count, ft)) {
                    int_array_push(&blk->succs, &blk->succ_count,
                                   &blk->succ_cap, ft, sf->arena);
                }
            }
            break;
        }
        case IR_RET:
        case IR_RET_VOID:
            /* No successors */
            break;
        default:
            /* Non-terminator at end: fall through to next block */
            if (b + 1 < sf->block_count) {
                int_array_push(&blk->succs, &blk->succ_count,
                               &blk->succ_cap, b + 1, sf->arena);
            }
            break;
        }
    }

    /* Build predecessor edges from successors, in ascending order */
    for (int b = 0; b < sf->block_count; b++) {
        SSABlock *blk = &sf->blocks[b];
        for (int s = 0; s < blk->succ_count; s++) {
            SSABlock *succ = &sf->blocks[blk->succs[s]];
            int_array_push(&succ->preds, &succ->pred_count,
                           &succ->pred_cap, b, sf->arena);
        }
    }
}

/* Where is block b in the predecessors of blk? */
static int pred_index(const SSABlock *blk, int b)
{
    int lo = 0, hi = blk->pred_count - 1;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (blk->preds[mid] < b) lo = mid + 1;
        else                     hi = mid;
    }
    return lo;
}

/* ═════════════════════════════════════════════════════════════
 * Step 3: Compute Dominator Tree
 *
 * Iterative dominator algorithm (Cooper, Harvey, Kennedy 2001).
 * It works on positions in reverse postorder, where a block comes
 * after everything that dominates it.
 * ═════════════════════════════════════════════════════════════ */

/* The reachable blocks in reverse postorder; returns how many there are */
static int reverse_postorder(const SSAFunc *sf, int *order)
{
    int   n     = sf->block_count, top = 0, first = n;
    int  *stack = (int *)xmalloc((size_t)n * sizeof(int));
    int  *next  = (int *)xcalloc((size_t)n, sizeof(int));   /* successor to visit */
    bool *seen  = (bool *)xcalloc((size_t)n, sizeof(bool));

    stack[top++] = 0;
    seen[0] = true;
    while (top > 0) {
        int b = stack[top - 1];
        if (next[b] < sf->blocks[b].succ_count) {
            int s = sf->blocks[b].succs[next[b]++];
            if (!seen[s]) { seen[s] = true; stack[top++] = s; }
        } else {
            order[--first] = b;
            top--;
        }
    }
    memmove(order, order + first, (size_t)(n - first) * sizeof(int));
    free(stack);
    free(next);
    free(seen);
    return n - first;
}

static int intersect_doms(const int *doms, int a, int b)
{
    while (a != b) {
        while (a > b) a = doms[a];
        while (b > a) b = doms[b];
    }
    return a;
}

/* Number the blocks so that a block and everything it dominates have the
 * numbers from dom_first to dom_last */
static void number_dom_tree(SSAFunc *sf, const int *order, int count)
{
    for (int i = count - 1; i >= 0; i--) {
        SSABlock *blk = &sf->blocks[order[i]];
        blk->dom_last++;                        /* so far the size of the subtree */
        if (blk->idom >= 0) sf->blocks[blk->idom].dom_last += blk->dom_last;
    }
    int *next = (int *)xcalloc((size_t)sf->block_count, sizeof(int));
    for (int i = 0; i < count; i++) {
        SSABlock *blk = &sf->blocks[order[i]];
        int size = blk->dom_last;
        if (blk->idom >= 0) {
            blk->dom_first = next[blk->idom];
            next[blk->idom] += size;
        }
        blk->dom_last  = blk->dom_first + size - 1;
        next[order[i]] = blk->dom_first + 1;
    }
    free(next);
}

static void compute_dominators(SSAFunc *sf)
{
    int  n     = sf->block_count;
    int *order = (int *)xmalloc((size_t)n * sizeof(int));
    int *pos   = (int *)xmalloc((size_t)n * sizeof(int));   /* of a block, or -1 */
    int *doms  = (int *)xmalloc((size_t)n * sizeof(int));   /* by position */
    int  count = reverse_postorder(sf, order);

    for (int b = 0; b < n; b++) pos[b] = -1;
    for (int i = 0; i < count; i++) { pos[order[i]] = i; doms[i] = -1; }
    doms[0] = 0;

    bool changed = true;
    while (changed) {
        changed = false;
        for (int i = 1; i < count; i++) {
            const SSABlock *blk = &sf->blocks[order[i]];
            int dom = -1;
            for (int p = 0; p < blk->pred_count; p++) {
                int pred = pos[blk->preds[p]];
                if (pred < 0 || doms[pred] < 0) continue;
                dom = dom < 0 ? pred : intersect_doms(doms, pred, dom);
            }
            if (doms[i] != dom) { doms[i] = dom; changed = true; }
        }
    }

    /* Unreachable blocks have no dominator and stay out of the tree */
    for (int i = 1; i < count; i++)
        sf->blocks[order[i]].idom = order[doms[i]];
    for (int b = 1; b < n; b++) {
        if (pos[b] < 0) continue;
        SSABlock *parent = &sf->blocks[sf->blocks[b].idom];
        int_array_push(&parent->dom_children, &parent->dom_child_count,
                       &parent->dom_child_cap, b, sf->arena);
    }
    number_dom_tree(sf, order, count);

    free(order);
    free(pos);
    free(doms);
}

bool ssa_dominates(const SSAFunc *sf, int a, int b)
{
    const SSABlock *x = &sf->blocks[a], *y = &sf->blocks[b];
    return a == b || (x->dom_first <= y->dom_first && y->dom_first <= x->dom_last &&
                      y->idom >= 0);
}

/* ═════════════════════════════════════════════════════════════
 * Step 4: Compute Dominance Frontiers
 *
 * DF(b) = set of blocks where b's dominance ends.
 * Used for phi-function placement (Cytron's algorithm).
 * ═════════════════════════════════════════════════════════════ */

static void compute_dom_frontiers(SSAFunc *sf)
{
    for (int b = 0; b < sf->block_count; b++) {
        const SSABlock *blk = &sf->blocks[b];
        if (blk->pred_count < 2) continue;

        for (int p = 0; p < blk->pred_count; p++) {
            int runner = blk->preds[p];
            while (runner != -1 && runner != blk->idom) {
                SSABlock *r = &sf->blocks[runner];
                /* The way up from here has been walked before */
                if (r->df_count > 0 && r->dom_frontier[r->df_count - 1] == b) break;
                int_array_push(&r->dom_frontier, &r->df_count, &r->df_cap,
                               b, sf->arena);
                runner = r->idom;
            }
        }
    }
}

/* ═════════════════════════════════════════════════════════════
 * Step 5: Insert Phi Functions (Cytron's Algorithm)
 *
 * For each variable that is defined in multiple blocks,
 * insert a phi function at the dominance frontier of each
 * defining block. Iterate until no more phis are inserted.
 *
 * Only blocks that need the old value of the variable get a phi.
 * Most variables are used close to where they are set, so without
 * this there would be far more phis than instructions.
 * ═════════════════════════════════════════════════════════════ */

/* The blocks that belong to each temp */
typedef struct { int *blocks, count, cap; } BlockList;

/* Blocks do not come twice, because they are added in ascending order */
static void add_block(BlockList *l, int b, Arena *arena)
{
    if (l->count == 0 || l->blocks[l->count - 1] != b)
        int_array_push(&l->blocks, &l->count, &l->cap, b, arena);
}

static void find_defs_and_uses(SSAFunc *sf, BlockList *defs, BlockList *uses)
{
    for (int b = 0; b < sf->block_count; b++) {
        const SSABlock *blk = &sf->blocks[b];
        for (int i = blk->instr_start; i < blk->instr_end; i++) {
            const IRInstr *ins = &sf->ir_func->instrs[i];
            bool reads_dest = instr_dest_is_use(ins->op);
            const IROper *src[] = { &ins->src1, &ins->src2, &ins->dest };
            for (int k = 0; k < (reads_dest ? 3 : 2); k++) {
                if (src[k]->kind != OPER_TEMP) continue;
                /* Set earlier in the same block? */
                const BlockList *d = &defs[src[k]->temp_id];
                if (d->count > 0 && d->blocks[d->count - 1] == b) continue;
                add_block(&uses[src[k]->temp_id], b, sf->arena);
            }
            if (ins->dest.kind == OPER_TEMP && !reads_dest)
                add_block(&defs[ins->dest.temp_id], b, sf->arena);
        }
    }
}

SSAPhi *ssa_add_phi(SSAFunc *sf, int b, int temp)
{
    SSABlock *blk = &sf->blocks[b];
    size_t size = (size_t)blk->pred_count * sizeof(int);
    SSAPhi phi = { .dest = -1, .original = temp };     /* renamed later */
    phi.arg_count  = phi.arg_cap = blk->pred_count;
    phi.arg_blocks = blk->preds;
    phi.args       = (int *)arena_alloc(sf->arena, size);
    memset(phi.args, 0xFF, size);                      /* -1: no value */
    phi_array_push(&blk->phis, &blk->phi_count, &blk->phi_cap, phi, sf->arena);
    return &blk->phis[blk->phi_count - 1];
}

static void insert_phis(SSAFunc *sf)
{
    int n_temps = sf->ir_func->temp_count, n = sf->block_count;
    if (n_temps == 0) return;

    BlockList *defs = (BlockList *)arena_alloc(sf->arena, (size_t)n_temps * sizeof(BlockList));
    BlockList *uses = (BlockList *)arena_alloc(sf->arena, (size_t)n_temps * sizeof(BlockList));
    find_defs_and_uses(sf, defs, uses);

    /* Marks hold the number of the temp they are for, so nobody clears them */
    int *is_def   = (int *)xmalloc((size_t)n * sizeof(int));
    int *live_in  = (int *)xmalloc((size_t)n * sizeof(int));
    int *has_phi  = (int *)xmalloc((size_t)n * sizeof(int));
    int *worklist = (int *)xmalloc((size_t)n * 2 * sizeof(int));
    for (int b = 0; b < n; b++) is_def[b] = live_in[b] = has_phi[b] = -1;

    for (int t = 0; t < n_temps; t++) {
        if (defs[t].count < 2 || uses[t].count == 0) continue;
        for (int d = 0; d < defs[t].count; d++) is_def[defs[t].blocks[d]] = t;

        /* Go back from the uses to where the value comes from */
        int count = 0;
        for (int u = 0; u < uses[t].count; u++) {
            live_in[uses[t].blocks[u]] = t;
            worklist[count++] = uses[t].blocks[u];
        }
        while (count > 0) {
            const SSABlock *blk = &sf->blocks[worklist[--count]];
            for (int p = 0; p < blk->pred_count; p++) {
                int pred = blk->preds[p];
                if (is_def[pred] == t || live_in[pred] == t) continue;
                live_in[pred] = t;
                worklist[count++] = pred;
            }
        }

        /* A block can be queued twice: as a definition and for its phi */
        for (int d = 0; d < defs[t].count; d++) worklist[count++] = defs[t].blocks[d];
        while (count > 0) {
            const SSABlock *blk = &sf->blocks[worklist[--count]];
            for (int f = 0; f < blk->df_count; f++) {
                int y = blk->dom_frontier[f];
                if (has_phi[y] == t || live_in[y] != t) continue;
                has_phi[y] = t;
                ssa_add_phi(sf, y, t);
                if (is_def[y] != t) worklist[count++] = y;
            }
        }
    }

    free(is_def);
    free(live_in);
    free(has_phi);
    free(worklist);
}

/* ═════════════════════════════════════════════════════════════
 * Step 6: SSA Renaming
 *
 * Walk the dominator tree and rename all temp uses/defs to
 * fresh SSA versions. Phi function operands are filled in
 * based on the predecessor block context.
 * ═════════════════════════════════════════════════════════════ */

/* A definition the walk has passed, and the version that it hides */
typedef struct { int temp, hidden; } Renamed;

typedef struct {
    int     *version;       /* current version of each original temp */
    int      next;          /* the next free version */
    Renamed *done;          /* what to undo when the walk leaves a block */
    int      done_count;
} Renamer;

static int rename_def(Renamer *r, int temp)
{
    r->done[r->done_count++] = (Renamed){ temp, r->version[temp] };
    return r->version[temp] = r->next++;
}

static void rename_use(const Renamer *r, IROper *op)
{
    if (op->kind == OPER_TEMP) op->temp_id = r->version[op->temp_id];
}

static void rename_block(SSAFunc *sf, int block_id, Renamer *r)
{
    SSABlock *blk = &sf->blocks[block_id];

    for (int p = 0; p < blk->phi_count; p++)
        blk->phis[p].dest = rename_def(r, blk->phis[p].original);

    for (int i = blk->instr_start; i < blk->instr_end; i++) {
        IRInstr *ins = &sf->ir_func->instrs[i];
        rename_use(r, &ins->src1);
        rename_use(r, &ins->src2);
        if (instr_dest_is_use(ins->op))
            rename_use(r, &ins->dest);
        else if (ins->dest.kind == OPER_TEMP)
            ins->dest.temp_id = rename_def(r, ins->dest.temp_id);
    }

    /* Fill in phi arguments in successor blocks */
    for (int s = 0; s < blk->succ_count; s++) {
        SSABlock *succ = &sf->blocks[blk->succs[s]];
        if (succ->phi_count == 0) continue;
        int from = pred_index(succ, block_id);
        for (int p = 0; p < succ->phi_count; p++)
            succ->phis[p].args[from] = r->version[succ->phis[p].original];
    }
}

static void ssa_rename(SSAFunc *sf)
{
    int n_temps = sf->orig_temp_count;
    if (n_temps == 0) return;

    int defs = 0;
    for (int b = 0; b < sf->block_count; b++) defs += sf->blocks[b].phi_count;
    for (int i = 0; i < sf->ir_func->instr_count; i++)
        if (sf->ir_func->instrs[i].dest.kind == OPER_TEMP) defs++;

    /* The first version of a temp is the temp itself, without a value */
    Renamer r = { .next = n_temps };
    r.version = (int *)xmalloc((size_t)n_temps * sizeof(int));
    r.done    = (Renamed *)xmalloc((size_t)(defs + 1) * sizeof(Renamed));
    for (int t = 0; t < n_temps; t++) r.version[t] = t;

    /* The dominator tree can be as deep as the function is long, too deep
     * for recursion */
    typedef struct { int block, child, done; } Visit;
    Visit *path = (Visit *)xmalloc((size_t)sf->block_count * sizeof(Visit));
    int depth = 0;
    path[depth++] = (Visit){ 0, 0, 0 };
    rename_block(sf, 0, &r);
    while (depth > 0) {
        Visit *v = &path[depth - 1];
        const SSABlock *blk = &sf->blocks[v->block];
        if (v->child < blk->dom_child_count) {
            int child = blk->dom_children[v->child++];
            path[depth++] = (Visit){ child, 0, r.done_count };
            rename_block(sf, child, &r);
            continue;
        }
        while (r.done_count > v->done) {
            Renamed d = r.done[--r.done_count];
            r.version[d.temp] = d.hidden;
        }
        depth--;
    }
    free(path);
    free(r.version);
    free(r.done);

    int next_ssa = r.next;
    sf->ssa_temp_count = next_ssa;

    /* Build def_block mapping */
    sf->def_block = (int *)arena_alloc(sf->arena,
                                        (size_t)next_ssa * sizeof(int));
    for (int i = 0; i < next_ssa; i++) sf->def_block[i] = -1;

    for (int b = 0; b < sf->block_count; b++) {
        SSABlock *blk = &sf->blocks[b];
        /* Phi defs */
        for (int p = 0; p < blk->phi_count; p++) {
            if (blk->phis[p].dest >= 0 && blk->phis[p].dest < next_ssa) {
                sf->def_block[blk->phis[p].dest] = b;
            }
        }
        /* Instruction defs */
        for (int i = blk->instr_start; i < blk->instr_end; i++) {
            IRInstr *ins = &sf->ir_func->instrs[i];
            if (ins->dest.kind == OPER_TEMP && ins->dest.temp_id >= 0
                && ins->dest.temp_id < next_ssa && !instr_dest_is_use(ins->op)) {
                sf->def_block[ins->dest.temp_id] = b;
            }
        }
    }
}

/* A block that something it dominates jumps back to starts a loop */
static void find_loop_headers(SSAFunc *sf)
{
    for (int b = 0; b < sf->block_count; b++)
        for (int s = 0; s < sf->blocks[b].succ_count; s++) {
            int target = sf->blocks[b].succs[s];
            if (ssa_dominates(sf, target, b)) sf->blocks[target].is_loop_header = true;
        }
}

/* ═════════════════════════════════════════════════════════════
 * SSA Construction – Public API
 * ═════════════════════════════════════════════════════════════ */

void ssa_construct(SSAFunc *sf, IRFunc *fn, Arena *arena)
{
    memset(sf, 0, sizeof(*sf));
    sf->ir_func = fn;
    sf->arena = arena;
    sf->orig_temp_count = fn->temp_count;
    sf->ssa_temp_count = fn->temp_count;

    /* Step 1: Build basic blocks */
    build_basic_blocks(sf);

    /* Step 2: Build CFG */
    build_cfg(sf);

    /* Step 3: Compute dominator tree */
    compute_dominators(sf);

    /* Step 4: Compute dominance frontiers */
    compute_dom_frontiers(sf);

    /* Step 5: Insert phi functions */
    insert_phis(sf);

    /* Step 6: SSA renaming */
    ssa_rename(sf);

    find_loop_headers(sf);
}

/* ═════════════════════════════════════════════════════════════
 * Parallel-Copy Sequentialization (Boissinot et al.)
 *
 * Phi-deconstruction produces *parallel* copies that must all
 * read their sources before any destination is written.
 * Naively emitting them sequentially causes the "lost-copy" bug
 * when a destination overwrites a source needed by a later copy,
 * and the "swap" bug when two copies form a cycle (a←b, b←a).
 *
 * Algorithm:
 *   1. Emit copies whose destination no other copy reads.  That
 *      may free the destination of the next one.
 *   2. Only cycles remain.  Break each one by saving a value of
 *      it in a fresh temporary.
 * ═════════════════════════════════════════════════════════════ */

typedef struct { int dest, src; } PhiCopy;

static IRInstr copy_instr(const int *size, int dest, int src)
{
    IRInstr mov = {0};
    mov.op   = IR_MOV;
    mov.dest = (IROper){ .kind = OPER_TEMP, .size = size[dest], .temp_id = dest };
    mov.src1 = (IROper){ .kind = OPER_TEMP, .size = size[dest], .temp_id = src };
    return mov;
}

/* The copies that wait at the moment, by temp */
typedef struct {
    int *readers;       /* How many copies still read the temp */
    int *writer;        /* The copy that writes it, plus 1 */
    int *ready;         /* Copies whose destination nobody reads any more */
} CopyOrder;

static void sequentialize_copies(SSAFunc *sf, const PhiCopy *copies, int count,
                                 CopyOrder *order, int *size, IRInstr *out,
                                 int *wp)
{
    int w = *wp, ready = 0;

    for (int i = 0; i < count; i++) {
        if (copies[i].dest == copies[i].src) continue;
        order->readers[copies[i].src]++;
        order->writer[copies[i].dest] = i + 1;
    }
    for (int i = count - 1; i >= 0; i--)
        if (order->writer[copies[i].dest] && !order->readers[copies[i].dest])
            order->ready[ready++] = i;

    while (ready > 0) {
        PhiCopy copy = copies[order->ready[--ready]];
        out[w++] = copy_instr(size, copy.dest, copy.src);
        order->writer[copy.dest] = 0;
        if (--order->readers[copy.src] == 0 && order->writer[copy.src])
            order->ready[ready++] = order->writer[copy.src] - 1;
    }

    /* Every value that is left is read by exactly one other copy: cycles */
    for (int i = 0; i < count; i++) {
        int first = copies[i].dest;
        if (!order->writer[first]) continue;
        int saved = sf->ssa_temp_count++;
        size[saved] = size[first];
        out[w++] = copy_instr(size, saved, first);
        for (int dest = first; order->writer[dest]; ) {
            int src = copies[order->writer[dest] - 1].src;
            out[w++] = copy_instr(size, dest, src == first ? saved : src);
            order->writer[dest] = 0;
            order->readers[src] = 0;
            dest = src;
        }
    }
    *wp = w;
}

/* ═════════════════════════════════════════════════════════════
 * SSA Destruction
 *
 * 1. Flatten blocks back into a linear instruction array
 * 2. Turn the phis into copies on the edges that lead to them; copies for
 *    the taken edge of a conditional jump get a block of their own
 * 3. Update the original IRFunc
 * ═════════════════════════════════════════════════════════════ */

static bool is_live_phi(const SSAPhi *phi)
{
    return !phi->eliminated && phi->dest >= 0;
}

static int size_group(int *group, int t)
{
    while (group[t] != t) t = group[t] = group[group[t]];
    return t;
}

/* How many bytes of the temps do the copies have to move?  A phi does not
 * know, but temps that are joined by phis hold the same kind of value: 8 bytes
 * if any instruction uses one of them as such, else 4. */
static int *find_copy_sizes(const SSAFunc *sf, int extra)
{
    const IRFunc *fn = sf->ir_func;
    int   count = sf->ssa_temp_count;
    int  *group = (int *)arena_alloc(sf->arena, (size_t)count * sizeof(int));
    int  *size  = (int *)arena_alloc(sf->arena,
                                     (size_t)(count + extra) * sizeof(int));
    for (int t = 0; t < count; t++) {
        group[t] = t;
        size[t]  = 4;
    }
    for (int b = 0; b < sf->block_count; b++) {
        const SSABlock *blk = &sf->blocks[b];
        for (int p = 0; p < blk->phi_count; p++) {
            const SSAPhi *phi = &blk->phis[p];
            for (int a = 0; is_live_phi(phi) && a < phi->arg_count; a++)
                if (phi->args[a] >= 0)
                    group[size_group(group, phi->args[a])] =
                        size_group(group, phi->dest);
        }
        for (int i = blk->instr_start; i < blk->instr_end; i++) {
            const IRInstr *ins = &fn->instrs[i];
            const IROper  *ops[] = { &ins->dest, &ins->src1, &ins->src2 };
            for (int k = 0; k < 3 && ins->op != IR_NOP; k++)
                if (ops[k]->kind == OPER_TEMP && ops[k]->size > 4)
                    size[ops[k]->temp_id] = 8;
        }
    }
    for (int t = 0; t < count; t++)
        if (size[t] == 8) size[size_group(group, t)] = 8;
    for (int t = 0; t < count; t++) size[t] = size[size_group(group, t)];
    return size;
}

/* For each temp the instruction that loads a constant into it, or -1 */
static int *find_constants(const SSAFunc *sf)
{
    const IRFunc *fn = sf->ir_func;
    int *load = (int *)arena_alloc(sf->arena, ((size_t)sf->ssa_temp_count + 1) *
                                              sizeof(int));
    for (int t = 0; t < sf->ssa_temp_count; t++) load[t] = -1;
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op == IR_LOAD_IMM && fn->instrs[i].dest.kind == OPER_TEMP)
            load[fn->instrs[i].dest.temp_id] = i;
    return load;
}

/* Emit the copies that the edge from -> to needs */
static void emit_edge_copies(SSAFunc *sf, int from, int to, CopyOrder *order,
                             int *size, const int *constant, IRInstr *out, int *wp)
{
    const SSABlock *blk = &sf->blocks[to];
    PhiCopy *copies = (PhiCopy *)arena_alloc(sf->arena,
                          (size_t)(blk->phi_count + 1) * sizeof(PhiCopy));
    IRInstr *loads = (IRInstr *)arena_alloc(sf->arena,
                          (size_t)(blk->phi_count + 1) * sizeof(IRInstr));
    int count = 0, load_count = 0;
    for (int p = 0; p < blk->phi_count; p++) {
        const SSAPhi *phi = &blk->phis[p];
        if (!is_live_phi(phi)) continue;
        for (int a = 0; a < phi->arg_count; a++) {
            int src = phi->args[a];
            /* No copy for a value that was never set on this path */
            if (phi->arg_blocks[a] != from || src < 0 || sf->def_block[src] < 0)
                continue;
            if (constant[src] >= 0) {
                IRInstr load = sf->ir_func->instrs[constant[src]];
                load.dest.temp_id = phi->dest;
                load.dest.size    = size[phi->dest];
                loads[load_count++] = load;
            } else {
                copies[count++] = (PhiCopy){ phi->dest, src };
            }
            break;
        }
    }
    sequentialize_copies(sf, copies, count, order, size, out, wp);
    for (int k = 0; k < load_count; k++) out[(*wp)++] = loads[k];
}

/* Upper bound for the instructions the phi copies of a block take */
static int count_live_phis(const SSABlock *blk)
{
    int count = 0;
    for (int p = 0; p < blk->phi_count; p++)
        if (is_live_phi(&blk->phis[p])) count++;
    return count;
}

void ssa_destruct(SSAFunc *sf)
{
    IRFunc *fn = sf->ir_func;

    int copies = 0, jumps = 0, most = 0;
    for (int b = 0; b < sf->block_count; b++) {
        const SSABlock *blk = &sf->blocks[b];
        for (int e = 0; e < blk->succ_count; e++, jumps++) {
            int count = count_live_phis(&sf->blocks[blk->succs[e]]);
            copies += count;
            most = AXIS_MAX(most, count);
        }
    }
    size_t temps = (size_t)sf->ssa_temp_count + 1;
    CopyOrder order = { arena_alloc(sf->arena, temps * sizeof(int)),
                        arena_alloc(sf->arena, temps * sizeof(int)),
                        arena_alloc(sf->arena, ((size_t)most + 1) * sizeof(int)) };
    memset(order.readers, 0, temps * sizeof(int));
    memset(order.writer,  0, temps * sizeof(int));
    /* Every second copy may need one more to break a cycle */
    int  cap  = fn->instr_count + 2 * copies + 2 * jumps + 1;
    int *size = find_copy_sizes(sf, copies);
    const int *constant = find_constants(sf);
    IRInstr *out = (IRInstr *)arena_alloc(sf->arena, (size_t)cap * sizeof(IRInstr));
    int w = 0, next_label = func_max_label(fn) + 1;

    for (int b = 0; b < sf->block_count; b++) {
        SSABlock *blk = &sf->blocks[b];
        int end = blk->instr_end;
        bool has_term = end > blk->instr_start &&
                        ir_ends_block(fn->instrs[end - 1].op);
        IRInstr last = has_term ? fn->instrs[end - 1] : (IRInstr){0};

        for (int i = blk->instr_start; i < end - (has_term ? 1 : 0); i++)
            out[w++] = fn->instrs[i];

        if ((last.op == IR_JZ || last.op == IR_JNZ) && blk->succ_count == 2) {
            /* The copies must only run if their edge is taken: the other path
             * and the condition may still need the old values.
             *     jz L        =>   jnz M; copies; jmp L; M:
             * If the copies turn out to need no code, the code generator
             * makes one jump of this again. */
            int jump = w++;
            emit_edge_copies(sf, b, blk->succs[0], &order, size, constant, out, &w);
            if (w > jump + 1) {
                out[w++] = (IRInstr){ .op = IR_JMP, .dest = last.dest,
                                      .loc = last.loc };
                last.op  = last.op == IR_JZ ? IR_JNZ : IR_JZ;
                last.dest.label_id = next_label++;
                out[w++] = (IRInstr){ .op = IR_LABEL, .dest = last.dest,
                                      .loc = last.loc };
            }
            out[jump] = last;
            emit_edge_copies(sf, b, blk->succs[1], &order, size, constant, out, &w);
            continue;
        }
        for (int e = 0; e < blk->succ_count; e++)
            emit_edge_copies(sf, b, blk->succs[e], &order, size, constant, out, &w);
        if (has_term) out[w++] = last;
    }

    fn->instrs = out;
    fn->instr_count = w;
    fn->instr_cap = cap;
    fn->temp_count = sf->ssa_temp_count;
}

/*     jz other                      constants
 *     constants; jmp L      =>      jnz L
 * other:                        other:
 */
static void remove_edge_block(SSAFunc *sf, int e)
{
    IRInstr  *code = sf->ir_func->instrs;
    SSABlock *blk  = &sf->blocks[e], *pred = &sf->blocks[e - 1];
    if (blk->pred_count != 1 || blk->preds[0] != e - 1 || blk->succ_count != 1 ||
        blk->succs[0] == e + 1 || count_live_phis(blk) > 0 || pred->succ_count != 2 ||
        pred->succs[0] != e + 1 || pred->succs[1] != e || blk->succs[0] == e ||
        sf->blocks[blk->succs[0]].idom == e ||      /* more than an edge */
        blk->instr_start != pred->instr_end || blk->instr_end <= blk->instr_start ||
        pred->instr_end <= pred->instr_start)
        return;
    int at = pred->instr_end - 1, end = blk->instr_end - 1;
    IRInstr jump = code[at];
    if ((jump.op != IR_JZ && jump.op != IR_JNZ) || code[end].op != IR_JMP) return;
    for (int i = at + 1; i < end; i++)
        if (code[i].op != IR_NOP && code[i].op != IR_LOAD_IMM) return;

    for (int i = at; i < end; i++) {
        code[i] = i + 1 < end ? code[i + 1] : (IRInstr){ .op = IR_NOP };
        if (code[i].op == IR_LOAD_IMM) sf->def_block[code[i].dest.temp_id] = e - 1;
    }
    jump.op   = jump.op == IR_JZ ? IR_JNZ : IR_JZ;
    jump.dest = code[end].dest;
    code[end] = jump;

    SSABlock *to = &sf->blocks[blk->succs[0]];
    for (int k = 0; k < to->pred_count; k++)
        if (to->preds[k] == e) to->preds[k] = e - 1;
    for (int p = 0; p < to->phi_count; p++)
        for (int a = 0; a < to->phis[p].arg_count; a++)
            if (to->phis[p].arg_blocks[a] == e) to->phis[p].arg_blocks[a] = e - 1;
    pred->succs[0]  = blk->succs[0];
    pred->succs[1]  = e + 1;
    pred->instr_end = blk->instr_start = blk->instr_end;
    blk->pred_count = blk->succ_count = 0;
}

void ssa_remove_edge_blocks(SSAFunc *sf)
{
    for (int e = 1; e + 1 < sf->block_count; e++) remove_edge_block(sf, e);
}

void ssa_func_free(SSAFunc *sf)
{
    /* Everything is arena-allocated, so nothing to free individually */
    memset(sf, 0, sizeof(*sf));
}
