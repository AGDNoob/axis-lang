/*
 * opt_jumps.c – Remove needless jumps and code that is never reached.
 */

#include "axis_opt.h"
#include <string.h>
#include <stdlib.h>

/* ═════════════════════════════════════════════════════════════
 * Clean up the jumps of a function
 *
 *   - a jump that leads to another jump goes to its target at once
 *   - a jump to the next instruction is removed
 *   - "jz A; jmp B; A:" becomes "jnz B; A:"
 *   - a conditional jump on a constant is removed or always taken
 *   - code behind a jump or return, and labels without jumps are removed
 *
 * One of these can make another one possible, so all of it is repeated until
 * nothing changes any more.
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    IRFunc *fn;
    int    *label_at;       /* label → its instruction, -1 if there is none */
    int    *refs;           /* label → jumps to it */
    int    *next;           /* instruction → the first one from there on that
                             * is no label */
} Jumps;

static bool is_jump(IROpcode op)
{
    return op == IR_JMP || op == IR_JZ || op == IR_JNZ;
}

static bool ends_flow(IROpcode op)
{
    return op == IR_JMP || op == IR_RET || op == IR_RET_VOID;
}

/* Does the label come directly after instruction i? */
static bool is_next(const Jumps *j, int label, int i)
{
    int at = j->label_at[label];
    return at > i && at < j->next[i + 1];
}

/* Where does a jump to the label lead in the end? */
static int final_target(const Jumps *j, int label, bool keep_loops)
{
    const IRFunc *fn = j->fn;
    for (int hops = 0; hops < 16; hops++) {
        int i = j->next[j->label_at[label]];
        if (i == fn->instr_count || fn->instrs[i].op != IR_JMP) break;
        int to = fn->instrs[i].dest.label_id;
        if (to == label || (keep_loops && j->label_at[to] <= i)) break;
        label = to;
    }
    /* The first one of several labels in a row */
    int at = j->label_at[label];
    while (at > 0 && fn->instrs[at - 1].op == IR_LABEL) at--;
    return fn->instrs[at].dest.label_id;
}

static bool clean_once(Jumps *j, bool keep_loops)
{
    IRFunc *fn = j->fn;
    bool changed = false;

    j->next[fn->instr_count] = fn->instr_count;
    for (int i = fn->instr_count - 1; i >= 0; i--) {
        const IRInstr *ins = &fn->instrs[i];
        j->next[i] = ins->op == IR_LABEL ? j->next[i + 1] : i;
        if (ins->op == IR_LABEL) {
            j->label_at[ins->dest.label_id] = i;
            j->refs[ins->dest.label_id] = 0;
        }
    }

    for (int i = 0; i < fn->instr_count; i++) {
        IRInstr *ins = &fn->instrs[i];
        if (!is_jump(ins->op)) continue;
        int to = final_target(j, ins->dest.label_id, keep_loops);
        if (to != ins->dest.label_id) {
            ins->dest.label_id = to;
            changed = true;
        }
        j->refs[to]++;
    }

    bool reached = true;
    int  w = 0;
    for (int i = 0; i < fn->instr_count; i++) {
        IRInstr ins = fn->instrs[i];
        if (ins.op == IR_LABEL && j->refs[ins.dest.label_id] == 0) {
            changed = true;
            continue;
        }
        if (ins.op == IR_LABEL) reached = true;

        int  to   = is_jump(ins.op) ? ins.dest.label_id : -1;
        bool keep = reached;
        if (reached && (ins.op == IR_JZ || ins.op == IR_JNZ)) {
            if (ins.src1.kind == OPER_IMM) {
                keep = (ins.src1.imm == 0) == (ins.op == IR_JZ);
                ins.op   = IR_JMP;
                ins.src1 = (IROper){ 0 };
                changed  = true;
            } else if (i + 1 < fn->instr_count && fn->instrs[i + 1].op == IR_JMP &&
                       is_next(j, to, i + 1)) {
                j->refs[to]--;
                ins.op = ins.op == IR_JZ ? IR_JNZ : IR_JZ;
                to = ins.dest.label_id = fn->instrs[++i].dest.label_id;
                changed = true;
            }
        }
        if (keep && to >= 0 && is_next(j, to, i)) keep = false;

        if (!keep) {
            if (to >= 0) j->refs[to]--;
            changed = true;
            continue;
        }
        if (ends_flow(ins.op)) reached = false;
        fn->instrs[w++] = ins;
    }
    fn->instr_count = w;
    return changed;
}

static void remove_nops(IRFunc *fn)
{
    int w = 0;
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op != IR_NOP) fn->instrs[w++] = fn->instrs[i];
    fn->instr_count = w;
}

void opt_clean_jumps(IRFunc *fn, bool keep_loops)
{
    enum { MAX_ROUNDS = 10 };
    remove_nops(fn);

    size_t labels = (size_t)func_max_label(fn) + 2;
    Jumps j = { .fn = fn };
    j.label_at = (int *)xcalloc(labels, sizeof(int));
    j.refs     = (int *)xcalloc(labels, sizeof(int));
    j.next     = (int *)xmalloc(((size_t)fn->instr_count + 1) * sizeof(int));
    for (int n = 0; n < MAX_ROUNDS && clean_once(&j, keep_loops); n++) { }
    free(j.label_at);
    free(j.refs);
    free(j.next);
}
