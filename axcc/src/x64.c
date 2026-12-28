/*
 * x64.c – x86-64 native code generator for the AXIS compiler.
 *
 * For every function:
 *   1. select:   decide which IR instructions become one machine instruction
 *                (a comparison and the jump that uses it, for example).
 *   2. allocate: regalloc.c puts temps into registers or stack slots.
 *   3. emit:     translate one IR instruction after the other.  An instruction
 *                that needs a register for an intermediate result takes one
 *                that is free at that point.  If there is none, it reserves
 *                one, and steps 2 and 3 are repeated.
 *   4. relax:    give jumps to nearby places their short form.
 *
 * Stack frame, from RSP upwards:
 *   arguments 5 and up of calls | slots of temps | variables | saved registers
 * There is no frame pointer.  Variables are at frame_size + stack_off with a
 * negative stack_off.
 *
 * Calling convention, the same on Windows and Linux: arguments in RCX, RDX,
 * R8, R9 and then on the stack, result in RAX; RAX, RCX, RDX and R8-R11 may
 * be changed by the callee.
 *
 * Integer temps of up to 4 bytes: the upper half of the register is the zero
 * or sign extension of the lower half.
 */

#include "axis_x64.h"
#include "axis_opt.h"
#include "axis_regalloc.h"

static const int arg_regs[4] = { RCX, RDX, R8, R9 };

/* Runtime helpers, written by the PE and ELF writers */
static const char RT_WRITE_I64[]   = "__axis_write_i64";
static const char RT_WRITE_U64[]   = "__axis_write_u64";
static const char RT_WRITE_STR[]   = "__axis_write_str";
static const char RT_WRITE_BOOL[]  = "__axis_write_bool";
static const char RT_WRITE_CHAR[]  = "__axis_write_char";
static const char RT_WRITE_NL[]    = "__axis_write_nl";
static const char RT_READ_I64[]    = "__axis_read_i64";
static const char RT_READ_LINE[]   = "__axis_read_line";
static const char RT_READ_FAILED[] = "__axis_read_failed";
static const char RT_DIV_ZERO[]    = "__axis_div_zero";
static const char RT_STR_CONCAT[]  = "__axis_str_concat";
static const char RT_STR_EQ[]      = "__axis_str_eq";

/* A place in the code whose size is not final yet */
typedef struct {
    int  pos;
    int  size;
    int  label;             /* jump target, or -1 for an alignment */
    int  cc;                /* condition, or -1 for a plain jump */
    bool is_short;
    int  loop_end;          /* alignment: the last jump back to it, or -1 */
    int  new_pos, new_size;
} Fixup;

/* The processor reads code in pieces of this size.  A short loop runs faster if
 * it is not spread over two of them. */
#define CODE_LINE 64

/* Parameter on the stack of the caller that can stay there */
typedef struct {
    int stack_off;
    int index;
} ParamHome;

/* Division by -1, which 'idiv' cannot do for the smallest number */
typedef struct {
    int  label, back;       /* where it starts, and where to go on */
    bool wide;
} NegDivision;

/* Tests of one value for several constants, done with one jump through a table */
typedef struct {
    IROper  value;
    int64_t low;            /* the first entry is for this value */
    int     count;
    int    *labels;         /* entry -> where to go */
    int     other;          /* label for all other values */
    int     label;          /* the table itself, after the function */
    int     used_at;        /* place in the code that needs its address */
} JumpTable;

typedef struct {
    X64Ctx       *ctx;
    CodeBuf      *cb;
    const IRFunc *fn;
    Arena        *arena;    /* memory for this function only */

    InstrInfo    *info;
    RegAlloc      ra;
    int           cur;      /* the instruction that is being translated */
    uint32_t      taken;    /* registers for its intermediate results */
    int           spare;    /* one more that it may use, or NO_REG */
    bool          retry;    /* a register was missing */
    CondCode      cc;       /* condition after the last comparison */

    EntryTemp    *entry;
    int           entry_count;
    ParamHome    *homes;
    int           home_count;
    bool         *param_used;   /* has to be copied to its variable */

    int           call_area;    /* bytes for arguments on the stack */
    int           frame_size;
    int           saved[8], saved_count;
    bool          makes_calls;

    Fixup        *fixups;
    int           fixup_count, fixup_cap;
    int           first_reloc;
    int           div_zero_label;   /* -1 = not needed */
    NegDivision  *neg_divs;         /* after the function */
    int           neg_div_count, neg_div_cap;
    int           end_label;
    int          *label_at;          /* instruction with a label           */
    int          *jumps_to;          /* label -> number of jumps to it     */

    JumpTable    *tables;
    int           table_count;
    int          *table_at;          /* instruction -> number of the table that
                                      * starts there, IN_TABLE or NO_TABLE */
    int          *label_after;       /* instruction -> label after it, or -1 */
    int           skip;              /* jump that is not needed any more   */
} Gen;

enum { NO_TABLE = -1, IN_TABLE = -2 };      /* Gen.table_at */

_Noreturn static void x64_error(const char *what, int value)
{
    fprintf(stderr, "\n  \033[1;31merror:\033[0m %s %d\n", what, value);
    exit(1);
}

/* ═════════════════════════════════════════════════════════════
 * Relocations, labels and jumps
 * ═════════════════════════════════════════════════════════════ */

static void add_reloc(X64Ctx *ctx, RelocKind kind, int offset, const char *sym,
                      int label)
{
    if (ctx->reloc_count >= ctx->reloc_cap) {
        ctx->reloc_cap = ctx->reloc_cap ? ctx->reloc_cap * 2 : 64;
        ctx->relocs = (Reloc *)xrealloc(ctx->relocs, (size_t)ctx->reloc_cap *
                                                     sizeof(Reloc));
    }
    Reloc *r        = &ctx->relocs[ctx->reloc_count++];
    r->kind         = kind;
    r->offset       = offset;
    r->target_sym   = sym;
    r->target_label = label;
    r->addend       = 0;
}

static void set_label(X64Ctx *ctx, int id, int offset)
{
    if (id >= ctx->label_cap) {
        ctx->label_cap     = AXIS_MAX(ctx->label_cap * 2, id + 64);
        ctx->label_offsets = (int *)xrealloc(ctx->label_offsets,
                                             (size_t)ctx->label_cap * sizeof(int));
    }
    ctx->label_offsets[id] = offset;
}

static void add_fixup(Gen *g, int size, int label, int cc)
{
    if (g->fixup_count == g->fixup_cap) {
        g->fixup_cap = g->fixup_cap ? g->fixup_cap * 2 : 64;
        g->fixups = (Fixup *)xrealloc(g->fixups, (size_t)g->fixup_cap *
                                                 sizeof(Fixup));
    }
    Fixup f = { g->cb->len, size, label, cc, false, -1, 0, 0 };
    g->fixups[g->fixup_count++] = f;
}

static void emit_jump(Gen *g, int label)
{
    add_fixup(g, 5, label, -1);
    asm_jmp(g->cb);
}

static void emit_branch(Gen *g, CondCode cc, int label)
{
    add_fixup(g, 6, label, (int)cc);
    asm_jcc(g->cb, cc);
}

/* -O2 and -O3, but -Os does not want to be larger */
static bool aligns_code(const X64Ctx *ctx)
{
    return ctx->opt_level == 2 || ctx->opt_level == 3;
}

/* Continue at a multiple of 'alignment'.  How much is needed for that turns out
 * at the end, so take as much as it can be. */
static void emit_align(Gen *g, int alignment)
{
    add_fixup(g, CODE_LINE - 1, -1, alignment);
    asm_nop(g->cb, CODE_LINE - 1);
}

static void emit_call(Gen *g, const char *name)
{
    add_reloc(g->ctx, RELOC_REL32, asm_call(g->cb), name, 0);
}

/* The last fixup before an offset, or -1 */
static int fixup_before(const Gen *g, int offset)
{
    int lo = 0, hi = g->fixup_count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (g->fixups[mid].pos < offset) lo = mid + 1;
        else                             hi = mid;
    }
    return lo - 1;
}

/* Where does an offset end up after changing the size of all fixups? */
static int moved_offset(const Gen *g, int offset)
{
    int i = fixup_before(g, offset);
    if (i < 0) return offset;
    const Fixup *f = &g->fixups[i];
    return offset - (f->pos + f->size) + f->new_pos + f->new_size;
}

/* Find the end of each loop with an alignment in front */
static void find_loop_ends(Gen *g)
{
    for (int i = 0; i < g->fixup_count; i++) {
        const Fixup *jump = &g->fixups[i];
        if (jump->label < 0) continue;
        int target = g->ctx->label_offsets[jump->label];
        int k = target < jump->pos ? fixup_before(g, target) : -1;
        if (k >= 0 && g->fixups[k].label < 0 &&
            g->fixups[k].pos + g->fixups[k].size == target)
            g->fixups[k].loop_end = i;
    }
}

static int jump_size(const Fixup *f) { return f->is_short ? 2 : f->size; }

/* The size of alignment k: up to the next multiple, but if the loop behind it
 * fits into one line, so far that it does not begin in one and end in the next */
static int align_size(const Gen *g, int k)
{
    const Fixup *f = &g->fixups[k];
    int size = -f->new_pos & (f->cc - 1);
    if (f->loop_end < 0) return size;

    const Fixup *end = &g->fixups[f->loop_end];
    int loop = end->pos + end->size - (f->pos + f->size);
    for (int i = k + 1; i <= f->loop_end; i++) {
        if (g->fixups[i].label < 0) return size;        /* a loop inside */
        loop -= g->fixups[i].size - jump_size(&g->fixups[i]);
    }
    int lines = AXIS_ALIGN(loop, CODE_LINE);
    while ((f->new_pos + size) % CODE_LINE + loop > lines) size += f->cc;
    return size;
}

static void place_fixups(Gen *g)
{
    int shift = 0;                          /* bytes saved so far */
    for (int i = 0; i < g->fixup_count; i++) {
        Fixup *f = &g->fixups[i];
        f->new_pos  = f->pos - shift;
        f->new_size = f->label < 0 ? align_size(g, i) : jump_size(f);
        shift = f->pos + f->size - (f->new_pos + f->new_size);
    }
}

static bool in_short_range(const Gen *g, const Fixup *f)
{
    int distance = moved_offset(g, g->ctx->label_offsets[f->label]) -
                   (f->new_pos + 2);
    return distance >= -128 && distance <= 127;
}

/* Choose the size of all jumps, move the code together and fill in the
 * targets.  Shorter jumps bring others within reach, so look a few times. */
static void relax_jumps(Gen *g)
{
    bool changed = true;
    find_loop_ends(g);
    place_fixups(g);
    for (int round = 0; changed && round < 4; round++) {
        changed = false;
        for (int i = 0; i < g->fixup_count; i++) {
            Fixup *f = &g->fixups[i];
            if (f->label < 0 || f->is_short || !in_short_range(g, f)) continue;
            f->is_short = changed = true;
        }
        place_fixups(g);
    }
    /* An alignment may have grown and pushed a target out of reach again */
    do {
        changed = false;
        for (int i = 0; i < g->fixup_count; i++) {
            Fixup *f = &g->fixups[i];
            if (!f->is_short || in_short_range(g, f)) continue;
            f->is_short = false;
            changed = true;
        }
        if (changed) place_fixups(g);
    } while (changed);

    CodeBuf *cb = g->cb;
    int end = cb->len;
    for (int i = 0; i < g->fixup_count; i++) {
        Fixup *f = &g->fixups[i];
        cb->len = f->new_pos;
        if (f->label < 0) {
            asm_nop(cb, f->new_size);
        } else {
            int target = moved_offset(g, g->ctx->label_offsets[f->label]);
            int distance = target - (f->new_pos + f->new_size);
            if (f->is_short) {
                code_u8(cb, f->cc < 0 ? 0xEB : 0x70 | f->cc);
                code_u8(cb, distance);
            } else {
                int at = f->cc < 0 ? asm_jmp(cb) : asm_jcc(cb, (CondCode)f->cc);
                code_patch32(cb, at, (uint32_t)distance);
            }
        }
        int from = f->pos + f->size;
        int next = i + 1 < g->fixup_count ? g->fixups[i + 1].pos : end;
        memmove(cb->data + cb->len, cb->data + from, (size_t)(next - from));
        cb->len += next - from;
    }
    for (int i = g->first_reloc; i < g->ctx->reloc_count; i++)
        g->ctx->relocs[i].offset = moved_offset(g, g->ctx->relocs[i].offset);
}

/* ═════════════════════════════════════════════════════════════
 * Selection
 * ═════════════════════════════════════════════════════════════ */

/* Split a factor into 1, 2, 4 or 8, which an address can contain, and the
 * rest.  A rest of 1, 3, 5 or 9 needs no multiplication. */
static int split_scale(int factor, int *rest)
{
    for (int s = 8; s >= 1; s /= 2) {
        if (factor % s) continue;
        *rest = factor / s;
        if (*rest == 1 || *rest == 3 || *rest == 5 || *rest == 9) return s;
    }
    int s = factor % 8 == 0 ? 8 : factor % 4 == 0 ? 4 : factor % 2 == 0 ? 2 : 1;
    *rest = factor / s;
    return s;
}

static int elem_size(const IRInstr *ins)
{
    return ins->extra & 0xFF ? ins->extra & 0xFF : 8;
}

static int index_scale(const IRInstr *ins)
{
    if (ins->scale) return ins->scale;
    return ins->op == IR_LEA ? 1 : elem_size(ins);
}

/* Do the CPU flags survive the machine code of the instruction?  A conditional
 * move sets them for its own condition. */
static bool leaves_flags(const IRInstr *ins)
{
    switch (ins->op) {
    case IR_NOP:        case IR_MOV:         case IR_LOAD_IMM:
    case IR_LOAD_STR:   case IR_LOAD_VAR:    case IR_STORE_VAR:
    case IR_FIELD_LOAD: case IR_FIELD_STORE: case IR_STORE_IND:
    case IR_SEXT:       case IR_ZEXT:        case IR_TRUNC:
    case IR_ARG:
        return true;
    case IR_INDEX_LOAD: case IR_INDEX_STORE: case IR_LEA: {
        int rest;
        split_scale(index_scale(ins), &rest);
        return rest == 1 || rest == 3 || rest == 5 || rest == 9;
    }
    default:
        return false;
    }
}

static bool is_temp(const IROper *op, int t)
{
    return op->kind == OPER_TEMP && op->temp_id == t;
}

/* What the selection knows while it walks through a block */
typedef struct {
    int  *def;              /* temp -> its last definition plus one */
    int  *uses;             /* definition -> reads in the same block */
    bool *exposed;          /* temp -> also read in other blocks? */
    int   block;            /* first instruction of the block */
    int   last_write;       /* the last one that wrote memory, or a call */
} Select;

/* The definition of a temp, if it is in this block and has no other reader */
static int only_use_of(const Gen *g, const Select *s, const IROper *op)
{
    if (op->kind != OPER_TEMP || s->exposed[op->temp_id]) return -1;
    int k = s->def[op->temp_id] - 1;
    if (k < s->block || s->uses[k] != 1) return -1;
    return g->info[k].at == k && g->info[k].part < 0 && !g->info[k].drop ? k : -1;
}

/* Do the operands of instruction k still have the same values? */
static bool operands_unchanged(const Gen *g, const Select *s, int k)
{
    const IROper *ops[] = { &g->fn->instrs[k].src1, &g->fn->instrs[k].src2 };
    for (int i = 0; i < 2; i++)
        if (ops[i]->kind == OPER_TEMP && s->def[ops[i]->temp_id] > k)
            return false;
    return true;
}

static void include_part(Gen *g, int part, int in, int operand)
{
    g->info[part].at    = in;
    g->info[part].drop |= DROP_DEST;
    g->info[in].part    = part;
    g->info[in].drop   |= (uint8_t)operand;
}

/* base + index * scale: one LEA instead of a shift and an addition */
static void select_scaled_add(Gen *g, const Select *s, int i)
{
    const IRInstr *add = &g->fn->instrs[i];
    const IROper  *ops[] = { &add->src2, &add->src1 };
    for (int n = 0; n < 2; n++) {
        int k = only_use_of(g, s, ops[n]);
        if (k < 0) continue;
        const IRInstr *mul = &g->fn->instrs[k];
        int64_t v = mul->src2.kind == OPER_IMM ? mul->src2.imm : 0;
        bool fits = (mul->op == IR_SHL && v >= 1 && v <= 3) ||
                    (mul->op == IR_MUL && (v == 2 || v == 4 || v == 8));
        if (!fits || mul->src1.kind != OPER_TEMP ||
            (mul->dest.size == 8) != (add->dest.size == 8) ||
            !operands_unchanged(g, s, k))
            continue;
        include_part(g, k, i, n == 0 ? DROP_SRC2 : DROP_SRC1);
        return;
    }
}

/* (x & y) == 0: TEST instead of AND and CMP */
static void select_test(Gen *g, const Select *s, int i, const IROper *value)
{
    int k = only_use_of(g, s, value);
    if (k >= 0 && g->fn->instrs[k].op == IR_BIT_AND &&
        operands_unchanged(g, s, k))
        include_part(g, k, i, DROP_SRC1);
}

static bool is_load(IROpcode op)
{
    return op == IR_LOAD_VAR || op == IR_FIELD_LOAD || op == IR_INDEX_LOAD;
}

/* The load of 'size' bytes that is only there for this operand and could as
 * well happen at instruction i */
static int load_for(const Gen *g, const Select *s, const IROper *op, int size)
{
    int k = only_use_of(g, s, op);
    MemAccess at;
    if (k < 0 || !is_load(g->fn->instrs[k].op) || s->last_write > k ||
        !leaves_flags(&g->fn->instrs[k]) || !operands_unchanged(g, s, k) ||
        !mem_access(&g->fn->instrs[k], &at))
        return -1;
    return at.size == size && g->fn->instrs[k].dest.size == size ? k : -1;
}

/* Is the value of the operand probably not needed after instruction i? */
static bool ends_at(const Gen *g, const Select *s, const IROper *op, int i)
{
    if (op->kind != OPER_TEMP) return true;
    int def = s->def[op->temp_id] - 1;
    if (!s->exposed[op->temp_id] && def >= s->block && s->uses[def] == 1) return true;
    for (int k = i; k < g->fn->instr_count && k < i + 40; k++) {
        const IRInstr *ins = &g->fn->instrs[k];
        if (k > i && ir_uses(ins, op->temp_id)) return false;
        if (ir_defines(ins, op->temp_id)) return true;
        if (ins->op == IR_LABEL || ins->op == IR_JMP) return false;
        if (ins->op == IR_RET || ins->op == IR_RET_VOID) return true;
    }
    return false;
}

/* An operand can come directly from memory.  If the other one is needed later
 * on, that saves nothing: it would have to be copied to another register. */
static void select_load(Gen *g, const Select *s, int i)
{
    const IRInstr *ins = &g->fn->instrs[i];
    if (g->info[i].part >= 0 || g->info[i].at != i) return;
    bool commutes = false, late = true;
    int  size = ins->dest.size;
    switch (ins->op) {
    case IR_ADD: case IR_BIT_AND: case IR_BIT_OR: case IR_BIT_XOR:
        if (ins->src2.kind == OPER_IMM) return;
        commutes = true;
        break;
    case IR_MUL:
        commutes = true;
        break;
    case IR_SUB:
        break;
    case IR_CMP_EQ: case IR_CMP_NE: case IR_CMP_LT: case IR_CMP_LE:
    case IR_CMP_GT: case IR_CMP_GE:
        size     = ins->src1.size;
        commutes = true;                        /* it can be turned around */
        late     = false;
        break;
    default:
        return;
    }
    if (size < 4 && !ir_is_cmp(ins->op)) size = 4;
    bool copies = !ir_is_cmp(ins->op) && ins->src2.kind != OPER_IMM;
    int  k = -1, operand = DROP_SRC2;
    if (!copies || ends_at(g, s, &ins->src1, i))
        k = load_for(g, s, &ins->src2, size);
    if (k < 0 && commutes && (!copies || ends_at(g, s, &ins->src2, i))) {
        k = load_for(g, s, &ins->src1, size);
        operand = DROP_SRC1;
    }
    if (k < 0 || size < 4) return;
    include_part(g, k, i, operand);
    g->info[k].late = late;
}

/* Conversions, conditional moves and jumps with a value from memory */
static void select_loaded_value(Gen *g, const Select *s, int i, int size)
{
    if (g->info[i].part >= 0 || g->info[i].at != i) return;
    int k = load_for(g, s, &g->fn->instrs[i].src1, size);
    if (k >= 0) include_part(g, k, i, DROP_SRC1);
}

static bool same_access(const IRInstr *x, const IRInstr *y)
{
    MemAccess a, b;
    if (!mem_access(x, &a) || !mem_access(y, &b)) return false;
    if (a.base.kind != b.base.kind || a.index.kind != b.index.kind ||
        a.size != b.size || a.disp != b.disp)
        return false;
    if (a.base.kind == OPER_STACK ? a.base.stack_off != b.base.stack_off
                                  : a.base.temp_id != b.base.temp_id)
        return false;
    return a.index.kind == OPER_NONE ||
           (a.index.temp_id == b.index.temp_id && a.scale == b.scale);
}

/* Load, change and store the same place: one instruction that changes memory */
static void select_update(Gen *g, const Select *s, int i, const IROper *value,
                          int operand)
{
    const IRInstr *fn = g->fn->instrs;
    MemAccess at;
    if (value->kind != OPER_TEMP || s->exposed[value->temp_id] ||
        g->info[i].keep_flags || !mem_access(&fn[i], &at) || at.size < 4 ||
        value->size != at.size)
        return;
    int k = s->def[value->temp_id] - 1;
    if (k < s->block || s->uses[k] != 1 || g->info[k].at != k || g->info[k].drop & DROP_DEST)
        return;
    const IRInstr *op = &fn[k];
    if (op->op != IR_ADD && op->op != IR_SUB && op->op != IR_BIT_AND &&
        op->op != IR_BIT_OR && op->op != IR_BIT_XOR)
        return;
    int part = g->info[k].part, load = -1, from = 0;
    if (part >= 0 && !is_load(fn[part].op)) return;
    if (part >= 0) {                            /* start again without it */
        g->info[part].at    = part;
        g->info[part].drop &= (uint8_t)~DROP_DEST;
        g->info[part].late  = false;
        g->info[k].part     = -1;
        g->info[k].drop     = 0;
    }
    for (int n = 0; n < 2 && load < 0; n++) {
        if (n == 1 && op->op == IR_SUB) break;
        load = load_for(g, s, n == 0 ? &op->src1 : &op->src2, at.size);
        from = n == 0 ? DROP_SRC1 : DROP_SRC2;
        if (load >= 0 && !same_access(&fn[load], &fn[i])) load = -1;
    }
    const IROper *other = from == DROP_SRC1 ? &op->src2 : &op->src1;
    bool fits = other->kind == OPER_TEMP ||
                (other->kind == OPER_IMM && other->imm >= INT32_MIN &&
                 other->imm <= INT32_MAX);
    if (load < 0 || !fits || !operands_unchanged(g, s, k)) {
        if (part >= 0) {
            include_part(g, part, k, is_temp(&op->src2, fn[part].dest.temp_id)
                                     ? DROP_SRC2 : DROP_SRC1);
            g->info[part].late = true;
        }
        return;
    }
    include_part(g, load, k, from);
    include_part(g, k, i, operand);
    g->info[load].at   = i;
    g->info[load].late = false;
}

/* A comparison whose result is only used by jumps and conditional moves in the
 * same block leaves it in the CPU flags.  If something in between changes the
 * flags, the comparison moves down to its first user. */
static void select_compare(Gen *g, const Select *s, int i)
{
    const IRInstr *cmp = &g->fn->instrs[i];
    const IRInstr *in  = g->info[i].part < 0 ? cmp    /* reads the operands */
                       : &g->fn->instrs[g->info[i].part];
    int t = cmp->dest.temp_id, wanted = s->uses[i];
    if (cmp->dest.kind != OPER_TEMP || s->exposed[t] || wanted < 1 || wanted > 4)
        return;

    int  users[4], count = 0;
    bool broken = false, moved = false;     /* flags changed / operands */
    for (int k = i + 1; count < wanted; k++) {
        if (k >= g->fn->instr_count || k > i + 100) return;
        const IRInstr *ins = &g->fn->instrs[k];
        if (ins->op == IR_LABEL) return;
        bool jump = ins->op == IR_JZ || ins->op == IR_JNZ;
        if ((jump && is_temp(&ins->src1, t)) ||
            (ins->op == IR_CMOV && is_temp(&ins->src2, t))) {
            if (ins->op == IR_CMOV && (is_temp(&ins->src1, t) ||
                                       is_temp(&ins->dest, t)))
                return;
            if (g->info[k].drop) return;
            users[count++] = k;
        } else if (ir_uses(ins, t)) {
            return;
        } else if (!leaves_flags(ins)) {
            if (count > 0) return;
            broken = true;
        }
        if (count == 0 && ins->dest.kind == OPER_TEMP &&
            (is_temp(&in->src1, ins->dest.temp_id) ||
             is_temp(&in->src2, ins->dest.temp_id)) &&
            ir_defines(ins, ins->dest.temp_id))
            moved = true;
        if (jump && count < wanted) return;
    }
    if (broken && (moved || cmp->op == IR_STR_EQ)) return;

    int from = broken ? users[0] : i + 1;
    for (int k = from; k <= users[count - 1]; k++) g->info[k].keep_flags = true;
    for (int k = 0; k < count; k++)
        g->info[users[k]].drop |= g->fn->instrs[users[k]].op == IR_CMOV
                                ? DROP_SRC2 : DROP_SRC1;
    g->info[i].drop |= DROP_DEST;
    if (broken) {
        g->info[i].at          = users[0];
        g->info[users[0]].part = i;
        if (g->info[i].part >= 0) g->info[g->info[i].part].at = users[0];
    }
}

static void select_parts(Gen *g)
{
    const IRFunc *fn = g->fn;
    int    n  = fn->instr_count;
    size_t tc = (size_t)fn->temp_count;
    Select s  = { arena_alloc(g->arena, tc * sizeof(int)),
                  arena_alloc(g->arena, (size_t)n * sizeof(int)),
                  arena_alloc(g->arena, tc * sizeof(bool)), 0, -1 };

    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < n; i++) {
            const IRInstr *ins = &fn->instrs[i];
            if (ins->op == IR_LABEL) s.block = i;
            if (pass == 0) {
                const IROper *ops[] = { &ins->src1, &ins->src2, &ins->dest };
                for (int k = 0; k < (ir_reads_dest(ins->op) ? 3 : 2); k++) {
                    if (ops[k]->kind != OPER_TEMP) continue;
                    int t = ops[k]->temp_id;
                    if (s.def[t] > s.block) s.uses[s.def[t] - 1]++;
                    else                    s.exposed[t] = true;
                }
            } else if (g->info[i].at == i) {
                if (ins->op == IR_ADD) select_scaled_add(g, &s, i);
                if (!ir_is_cmp(ins->op)) select_load(g, &s, i);
                if (ir_is_cmp(ins->op) || ins->op == IR_LOG_NOT ||
                           ins->op == IR_STR_EQ) {
                    if ((ins->op == IR_CMP_EQ || ins->op == IR_CMP_NE) &&
                        ins->src2.kind == OPER_IMM && ins->src2.imm == 0)
                        select_test(g, &s, i, &ins->src1);
                    select_compare(g, &s, i);
                    select_load(g, &s, i);
                } else if ((ins->op == IR_JZ || ins->op == IR_JNZ) &&
                           !g->info[i].drop) {
                    select_test(g, &s, i, &ins->src1);
                    int size = ins->src1.size;
                    if (size != 2) select_loaded_value(g, &s, i, size);
                } else if (ins->op == IR_SEXT || ins->op == IR_ZEXT) {
                    select_loaded_value(g, &s, i, ins->extra);
                } else if (ins->op == IR_CMOV && ins->dest.size >= 4) {
                    select_loaded_value(g, &s, i, ins->dest.size);
                } else if (ins->op == IR_STORE_VAR || ins->op == IR_STORE_IND) {
                    select_update(g, &s, i, &ins->src1, DROP_SRC1);
                } else if (ins->op == IR_FIELD_STORE || ins->op == IR_INDEX_STORE) {
                    select_update(g, &s, i, &ins->src2, DROP_SRC2);
                }
            }
            if (ir_writes_memory(ins->op) || ir_is_call(ins->op)) s.last_write = i;
            if (ins->dest.kind == OPER_TEMP &&
                (!ir_reads_dest(ins->op) || ins->op == IR_CMOV))
                s.def[ins->dest.temp_id] = i + 1;
        }
        s.block = 0;
        s.last_write = -1;
        memset(s.def, 0, tc * sizeof(int));
    }
}

/* ═════════════════════════════════════════════════════════════
 * Operands
 * ═════════════════════════════════════════════════════════════ */

/* Take a register for an intermediate result of the current instruction.
 * With 'whole' it stays free until the result is written, otherwise only while
 * the operands are read. */
static int scratch(Gen *g, bool whole)
{
    static const int order[] = {
        RAX, RCX, RDX, R8, R9, R10, R11, RBX, RSI, RDI, RBP, R12, R13, R14, R15
    };
    if (g->spare != NO_REG) {
        int r = g->spare;
        g->spare = NO_REG;
        return r;
    }
    InstrInfo *info = &g->info[g->cur];
    uint32_t usable = (CALLER_SAVED | g->ra.used) & ~g->taken;
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < (int)AXIS_ARRAY_LEN(order); k++) {
            int r = order[k];
            if (!(usable & REG_BIT(r))) continue;
            if (pass == 0 ? !(info->reserve & REG_BIT(r))
                          : !regalloc_is_free(&g->ra, r, g->cur, whole))
                continue;
            g->taken |= REG_BIT(r);
            return r;
        }
    for (int k = 0; k < (int)AXIS_ARRAY_LEN(order); k++) {
        int r = order[k];
        if (!(CALLER_SAVED & REG_BIT(r)) || (g->taken & REG_BIT(r))) continue;
        info->reserve |= (uint16_t)REG_BIT(r);
        g->taken |= REG_BIT(r);
        g->retry  = true;
        return r;
    }
    x64_error("no register left for instruction", g->cur);
}

/* The scratch register that is not needed any more, if there is one */
static int used_scratch(const Gen *g)
{
    uint32_t in_template = g->info[g->cur].clobber;
    for (int r = 0; r < REG_COUNT; r++)
        if (g->taken & ~in_template & REG_BIT(r)) return r;
    return NO_REG;
}

static bool fits_i32(int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; }

/* Can an instruction contain the constant?  One of 32 bits always can. */
static bool fits_imm(const IROper *op, bool wide)
{
    return op->kind == OPER_IMM && (!wide || fits_i32(op->imm));
}

static int reg_of(const Gen *g, const IROper *op)
{
    return op->kind == OPER_TEMP ? g->ra.reg[op->temp_id] : NO_REG;
}

static bool in_slot(const Gen *g, const IROper *op)
{
    return op->kind == OPER_TEMP && g->ra.slot[op->temp_id] >= 0;
}

static RM slot_mem(const Gen *g, int t)
{
    return rm_mem(RSP, g->call_area + g->ra.slot[t] * 8);
}

/* Bytes between RSP and the arguments that the caller put on the stack */
static int incoming_args(const Gen *g)
{
    return g->frame_size + g->saved_count * 8 + 8;
}

static RM incoming_arg(const Gen *g, int index)
{
    return rm_mem(RSP, incoming_args(g) + (index - 4) * 8);
}

static RM var_mem(const Gen *g, int stack_off)
{
    for (int i = 0; i < g->home_count; i++)
        if (g->homes[i].stack_off == stack_off)
            return incoming_arg(g, g->homes[i].index);
    return rm_mem(RSP, g->frame_size + stack_off);
}

static void load_const(Gen *g, int reg, int64_t v)
{
    asm_mov_imm(g->cb, reg, v, g->info[g->cur].keep_flags);
}

static RM access_mem(Gen *g, const IRInstr *ins);

/* The load that the current instruction includes, if the operand is its result */
static const IRInstr *loaded_by(const Gen *g, const IROper *op)
{
    int k = g->info[g->cur].part;
    for (; k >= 0; k = g->info[k].part)
        if (is_load(g->fn->instrs[k].op) && is_temp(op, g->fn->instrs[k].dest.temp_id))
            return &g->fn->instrs[k];
    return NULL;
}

static void load_into(Gen *g, int reg, const IROper *op)
{
    const IRInstr *load = loaded_by(g, op);
    if (load) {
        bool wide = load->dest.size == 8;
        asm_extend(g->cb, reg, access_mem(g, load), wide ? 8 : 4, false, false);
        return;
    }
    switch (op->kind) {
    case OPER_TEMP: {
        int from = g->ra.reg[op->temp_id];
        if (from == reg) return;
        if (from != NO_REG) asm_mov(g->cb, reg, from, op->size > 4);
        else asm_extend(g->cb, reg, slot_mem(g, op->temp_id),
                        g->ra.wide[op->temp_id] ? 8 : 4, false, false);
        return;
    }
    case OPER_IMM:
        load_const(g, reg, op->imm);
        return;
    case OPER_NONE:
        load_const(g, reg, 0);
        return;
    default:
        x64_error("unsupported operand kind", op->kind);
    }
}

/* The operand in a register: its own one or a scratch register */
static int use_reg(Gen *g, const IROper *op)
{
    int reg = reg_of(g, op);
    if (reg != NO_REG) return reg;
    reg = scratch(g, true);
    load_into(g, reg, op);
    return reg;
}

/* The operand for an instruction that can also read it from memory */
static RM use_rm(Gen *g, const IROper *op, bool wide)
{
    const IRInstr *load = loaded_by(g, op);
    if (load) return access_mem(g, load);
    if (in_slot(g, op) && (!wide || g->ra.wide[op->temp_id]))
        return slot_mem(g, op->temp_id);
    return rm_reg(use_reg(g, op));
}

/* Where to put the result: the register of dest, or a scratch register that
 * finish() stores.  'reuse': the operands are read before it is written. */
static int dest_reg(Gen *g, const IRInstr *ins, bool reuse)
{
    int reg = reg_of(g, &ins->dest);
    if (reg == NO_REG && reuse) reg = used_scratch(g);
    return reg != NO_REG ? reg : scratch(g, true);
}

static void finish(Gen *g, const IRInstr *ins, int reg)
{
    if (ins->dest.kind != OPER_TEMP) return;
    int t = ins->dest.temp_id;
    if (g->ra.reg[t] == NO_REG)
        asm_store(g->cb, slot_mem(g, t), reg, g->ra.wide[t] ? 8 : 4);
    else if (g->ra.reg[t] != reg)
        asm_mov(g->cb, g->ra.reg[t], reg, ins->dest.size > 4);
}

/* Allow the register of the result as a scratch register, if no operand is
 * in it.  Only for instructions that write the result as their last step. */
static void spare_dest(Gen *g, const IRInstr *ins, const IROper *a,
                       const IROper *b)
{
    int reg = reg_of(g, &ins->dest);
    if (reg != NO_REG && reg != reg_of(g, a) && reg != reg_of(g, b))
        g->spare = reg;
}

/* The memory at base + index * scale + disp */
static RM address(Gen *g, const IROper *base, const IROper *index, int scale,
                  int64_t disp)
{
    RM m = base->kind == OPER_STACK ? var_mem(g, base->stack_off)
                                    : rm_mem(use_reg(g, base), 0);
    disp += m.disp;
    if (index && index->kind == OPER_IMM) {
        disp += index->imm * scale;
    } else if (index && index->kind != OPER_NONE) {
        int rest;
        m.index = use_reg(g, index);
        m.scale = split_scale(scale, &rest);
        if (rest != 1) {
            int from = m.index;
            if (!(g->taken & REG_BIT(from))) m.index = scratch(g, true);
            if (rest == 3 || rest == 5 || rest == 9) {
                RM sum = { true, from, from, rest - 1, 0 };
                asm_lea(g->cb, m.index, sum, true);
            } else {
                asm_imul_imm(g->cb, m.index, rm_reg(from), rest, true);
            }
        }
    }
    if (fits_i32(disp)) {
        m.disp = (int)disp;
        return m;
    }
    int far = scratch(g, true);
    load_const(g, far, disp);
    RM sum = { true, far, m.reg, 1, 0 };
    if (m.reg == RSP) { sum.reg = RSP; sum.index = far; }
    asm_lea(g->cb, far, sum, true);
    m.reg  = far;
    m.disp = 0;
    return m;
}

/* The place that a load or store uses */
static RM access_mem(Gen *g, const IRInstr *ins)
{
    switch (ins->op) {
    case IR_LOAD_VAR:    return var_mem(g, ins->src1.stack_off);
    case IR_STORE_VAR:   return var_mem(g, ins->dest.stack_off);
    case IR_FIELD_LOAD:  return address(g, &ins->src1, NULL, 1, ins->src2.imm);
    case IR_FIELD_STORE: return address(g, &ins->dest, NULL, 1, ins->src1.imm);
    case IR_INDEX_LOAD:
        return address(g, &ins->src1, &ins->src2, index_scale(ins), ins->disp);
    case IR_INDEX_STORE:
        return address(g, &ins->dest, &ins->src1, index_scale(ins), ins->disp);
    default:             return address(g, &ins->dest, NULL, 1, 0);
    }
}

static void store_value(Gen *g, RM to, const IROper *v, int size)
{
    if (v->kind == OPER_IMM && (size < 8 || fits_i32(v->imm)))
        asm_store_imm(g->cb, to, (int32_t)v->imm, size);
    else
        asm_store(g->cb, to, use_reg(g, v), size);
}

/* Move values between registers, all at the same time: every value may be in
 * the register that another one goes to.  Changes 'from'. */
static void move_registers(Gen *g, const int *to, int *from, const bool *wide,
                           int count)
{
    for (;;) {
        int next = -1, blocked = -1;
        for (int i = 0; i < count && next < 0; i++) {
            if (from[i] == NO_REG || from[i] == to[i]) continue;
            next = i;
            for (int k = 0; k < count; k++)
                if (k != i && from[k] == to[i]) next = -1;
            if (next < 0) blocked = i;
        }
        if (next >= 0) {
            asm_mov(g->cb, to[next], from[next], wide[next]);
            from[next] = to[next];
            continue;
        }
        if (blocked < 0) return;
        /* A circle: swap two registers */
        int a = to[blocked], b = from[blocked];
        asm_xchg(g->cb, a, b);
        for (int k = 0; k < count; k++)
            from[k] = from[k] == a ? b : from[k] == b ? a : from[k];
    }
}

static void load_registers(Gen *g, const int *regs, const IROper *const *values,
                           int count)
{
    int  from[4] = { 0 };
    bool wide[4] = { false };
    for (int i = 0; i < count; i++) {
        from[i] = reg_of(g, values[i]);
        wide[i] = values[i]->size > 4;
    }
    move_registers(g, regs, from, wide, count);
    for (int i = 0; i < count; i++)
        if (reg_of(g, values[i]) == NO_REG) load_into(g, regs[i], values[i]);
}

/* ═════════════════════════════════════════════════════════════
 * Arithmetic
 * ═════════════════════════════════════════════════════════════ */

static bool same_reg(const Gen *g, const IROper *a, const IROper *b)
{
    int reg = reg_of(g, a);
    return reg != NO_REG && reg == reg_of(g, b);
}

/* Is dest = a op ... a change of one slot in memory? */
static bool same_slot(const Gen *g, const IRInstr *ins, const IROper *a)
{
    return in_slot(g, &ins->dest) && in_slot(g, a) &&
           g->ra.slot[ins->dest.temp_id] == g->ra.slot[a->temp_id] &&
           g->ra.wide[ins->dest.temp_id] == (ins->dest.size == 8);
}

static void gen_scaled_add(Gen *g, const IRInstr *ins)
{
    const IRInstr *mul = &g->fn->instrs[g->info[g->cur].part];
    const IROper  *other = g->info[g->cur].drop & DROP_SRC1 ? &ins->src2
                                                            : &ins->src1;
    bool wide = ins->dest.size == 8;
    RM m = { true, NO_REG, use_reg(g, &mul->src1), 1, 0 };
    m.scale = mul->op == IR_SHL ? 1 << mul->src2.imm : (int)mul->src2.imm;
    if (fits_imm(other, wide)) m.disp = (int)other->imm;
    else                       m.reg  = use_reg(g, other);
    int d = dest_reg(g, ins, true);
    asm_lea(g->cb, d, m, wide);
    finish(g, ins, d);
}

static void gen_alu(Gen *g, const IRInstr *ins, AluOp op)
{
    CodeBuf *cb = g->cb;
    bool wide = ins->dest.size == 8;
    const IROper *a = &ins->src1, *b = &ins->src2;
    if (op != ALU_SUB && b->kind != OPER_IMM &&
        (a->kind == OPER_IMM || same_reg(g, b, &ins->dest) ||
         same_slot(g, ins, b) || loaded_by(g, a))) {
        const IROper *t = a; a = b; b = t;
    }

    if (same_slot(g, ins, a)) {
        RM m = slot_mem(g, a->temp_id);
        if (fits_imm(b, wide))
            asm_alu_imm(cb, op, m, (int32_t)b->imm, wide ? 8 : 4);
        else
            asm_alu_store(cb, op, m, use_reg(g, b), wide);
        return;
    }

    int d  = dest_reg(g, ins, false);
    int ra = reg_of(g, a), rb = reg_of(g, b);

    /* An addition can go to another register */
    if (op == ALU_ADD && ra != NO_REG && ra != d) {
        RM m = rm_mem(ra, 0);
        if (rb != NO_REG)           m.index = rb;
        else if (fits_imm(b, wide)) m.disp  = (int)b->imm;
        if (m.index != NO_REG || fits_imm(b, wide)) {
            asm_lea(cb, d, m, wide);
            finish(g, ins, d);
            return;
        }
    }
    if (op == ALU_AND && b->kind == OPER_IMM &&
        (b->imm == 0xFF || b->imm == 0xFFFF)) {
        asm_extend(cb, d, use_rm(g, a, wide), b->imm == 0xFF ? 1 : 2, false, false);
        finish(g, ins, d);
        return;
    }
    if (rb == d && ra != d) {                       /* d = a - d */
        asm_unary(cb, UNARY_NEG, rm_reg(d), wide);
        op = ALU_ADD;
        b  = a;
    } else {
        load_into(g, d, a);
    }
    if (op == ALU_AND && b->kind == OPER_IMM && b->imm >= 0 &&
        b->imm <= 0xFFFFFFFFLL)
        asm_alu_imm(cb, op, rm_reg(d), (int32_t)b->imm, 4);
    else if (fits_imm(b, wide))
        asm_alu_imm(cb, op, rm_reg(d), (int32_t)b->imm, wide ? 8 : 4);
    else
        asm_alu(cb, op, d, use_rm(g, b, wide), wide);
    finish(g, ins, d);
}

static void gen_mul(Gen *g, const IRInstr *ins)
{
    CodeBuf *cb = g->cb;
    bool wide = ins->dest.size == 8;
    const IROper *a = &ins->src1, *b = &ins->src2;
    if (b->kind != OPER_IMM && (a->kind == OPER_IMM || loaded_by(g, a) ||
                                same_reg(g, b, &ins->dest))) {
        const IROper *t = a; a = b; b = t;
    }
    int d  = dest_reg(g, ins, false);
    int ra = reg_of(g, a);
    if (fits_imm(b, wide)) {
        int32_t v = (int32_t)b->imm;
        if (ra != NO_REG && (v == 3 || v == 5 || v == 9 || (v == 2 && ra != d))) {
            RM m = { true, ra, ra, v == 2 ? 1 : v - 1, 0 };
            asm_lea(cb, d, m, wide);
        } else if (v > 0 && (v & (v - 1)) == 0) {
            load_into(g, d, a);
            if (v == 2)     asm_alu(cb, ALU_ADD, d, rm_reg(d), wide);
            else if (v > 1) asm_shift(cb, SHIFT_LEFT, rm_reg(d),
                                      __builtin_ctz((unsigned)v), wide);
        } else {
            asm_imul_imm(cb, d, use_rm(g, a, wide), v, wide);
        }
    } else {
        load_into(g, d, a);
        asm_imul(cb, d, use_rm(g, b, wide), wide);
    }
    finish(g, ins, d);
}

static int div_zero_label(Gen *g)
{
    if (g->div_zero_label < 0) g->div_zero_label = g->end_label++;
    return g->div_zero_label;
}

/* Leave out the division if the divisor is 0 or -1.  One comparison finds both,
 * and what to do then is decided behind the function.  Returns the label to set
 * after the division. */
static int emit_divisor_test(Gen *g, RM by, bool wide)
{
    CodeBuf *cb = g->cb;
    if (g->neg_div_count == g->neg_div_cap) {
        g->neg_div_cap = g->neg_div_cap ? g->neg_div_cap * 2 : 16;
        g->neg_divs = (NegDivision *)xrealloc(g->neg_divs, (size_t)g->neg_div_cap *
                                                           sizeof(NegDivision));
    }
    NegDivision *n = &g->neg_divs[g->neg_div_count++];
    n->label = g->end_label++;
    n->back  = g->end_label++;
    n->wide  = wide;

    if (by.is_mem) {
        asm_mov_imm(cb, RDX, 1, false);
        asm_alu(cb, ALU_ADD, RDX, by, wide);
    } else {
        asm_lea(cb, RDX, rm_mem(by.reg, 1), wide);
    }
    asm_alu_imm(cb, ALU_CMP, rm_reg(RDX), 1, wide ? 8 : 4);
    emit_branch(g, CC_BE, n->label);
    return n->back;
}

/* RDX is the divisor + 1 and was just compared with 1.  x / -1 is -x, and the
 * remainder is the 0 that is in RDX already. */
static void emit_neg_divisions(Gen *g)
{
    for (int i = 0; i < g->neg_div_count; i++) {
        const NegDivision *n = &g->neg_divs[i];
        set_label(g->ctx, n->label, g->cb->len);
        emit_branch(g, CC_E, div_zero_label(g));
        asm_unary(g->cb, UNARY_NEG, rm_reg(RAX), n->wide);
        emit_jump(g, n->back);
    }
}

static void gen_div(Gen *g, const IRInstr *ins)
{
    CodeBuf *cb = g->cb;
    bool wide = ins->dest.size == 8;
    g->taken = REG_BIT(RAX) | REG_BIT(RDX);
    RM by = use_rm(g, &ins->src2, wide);
    if (!by.is_mem && (by.reg == RAX || by.reg == RDX)) {
        int r = scratch(g, true);
        asm_mov(cb, r, by.reg, wide);
        by.reg = r;
    }
    load_into(g, RAX, &ins->src1);
    bool is_known = ins->src2.kind == OPER_IMM && ins->src2.imm != 0;
    if (ins->extra) {
        if (!is_known) {
            if (by.is_mem) asm_alu_imm(cb, ALU_CMP, by, 0, wide ? 8 : 4);
            else           asm_test(cb, by, by.reg, wide);
            emit_branch(g, CC_E, div_zero_label(g));
        }
        asm_mov_imm(cb, RDX, 0, false);
        asm_unary(cb, UNARY_DIV, by, wide);
    } else {
        bool is_easy = is_known && ins->src2.imm != -1;
        int  back    = is_easy ? -1 : emit_divisor_test(g, by, wide);
        asm_cdq(cb, wide);
        asm_unary(cb, UNARY_IDIV, by, wide);
        if (!is_easy) set_label(g->ctx, back, cb->len);
    }
    finish(g, ins, ins->op == IR_DIV ? RAX : RDX);
}

/* One factor has to be in RAX, the upper half of the product is in RDX */
static void gen_mulhi(Gen *g, const IRInstr *ins)
{
    const IROper *a = &ins->src1, *b = &ins->src2;
    g->taken = REG_BIT(RAX) | REG_BIT(RDX);
    if (reg_of(g, b) == RAX || (b->kind == OPER_IMM && reg_of(g, a) != RAX)) {
        const IROper *t = a; a = b; b = t;
    }
    RM by = rm_reg(RDX);
    if (b->kind == OPER_IMM) load_into(g, RDX, b);
    else                     by = use_rm(g, b, true);
    load_into(g, RAX, a);
    asm_unary(g->cb, ins->extra ? UNARY_MUL : UNARY_IMUL, by, true);
    finish(g, ins, RDX);
}

static void gen_neg(Gen *g, const IRInstr *ins)
{
    bool wide = ins->dest.size == 8;
    if (same_slot(g, ins, &ins->src1)) {
        asm_unary(g->cb, UNARY_NEG, slot_mem(g, ins->dest.temp_id), wide);
        return;
    }
    int d = dest_reg(g, ins, false);
    load_into(g, d, &ins->src1);
    asm_unary(g->cb, UNARY_NEG, rm_reg(d), wide);
    finish(g, ins, d);
}

static void gen_shift(Gen *g, const IRInstr *ins)
{
    CodeBuf *cb = g->cb;
    bool     wide = ins->dest.size == 8;
    ShiftOp  op = ins->op == IR_SHL ? SHIFT_LEFT
                : ins->op == IR_ROL ? ROTATE_LEFT
                : ins->extra        ? SHIFT_RIGHT : SHIFT_ARITH;

    if (ins->src2.kind == OPER_IMM) {
        int count = (int)(ins->src2.imm & (wide ? 63 : 31));
        int d = dest_reg(g, ins, false), a = reg_of(g, &ins->src1);
        if (op == SHIFT_LEFT && count == 1 && a != NO_REG && a != d) {
            RM m = { true, a, a, 1, 0 };
            asm_lea(cb, d, m, wide);
        } else {
            load_into(g, d, &ins->src1);
            if (count == 1 && op == SHIFT_LEFT)
                asm_alu(cb, ALU_ADD, d, rm_reg(d), wide);
            else if (count)
                asm_shift(cb, op, rm_reg(d), count, wide);
        }
        finish(g, ins, d);
        return;
    }

    /* The count has to be in CL */
    int count = reg_of(g, &ins->src2), d = reg_of(g, &ins->dest);
    g->taken = REG_BIT(RCX);
    if (d == NO_REG || d == RCX || d == count) d = scratch(g, true);
    load_into(g, d, &ins->src1);
    load_into(g, RCX, &ins->src2);
    asm_shift_cl(cb, op, rm_reg(d), wide);
    finish(g, ins, d);
}

/* ═════════════════════════════════════════════════════════════
 * Comparisons and jumps
 * ═════════════════════════════════════════════════════════════ */

static CondCode condition(IROpcode op, bool is_unsigned, bool swapped)
{
    switch (op) {
    case IR_CMP_EQ: return CC_E;
    case IR_CMP_NE: return CC_NE;
    case IR_CMP_LT: op = swapped ? IR_CMP_GT : op; break;
    case IR_CMP_LE: op = swapped ? IR_CMP_GE : op; break;
    case IR_CMP_GT: op = swapped ? IR_CMP_LT : op; break;
    case IR_CMP_GE: op = swapped ? IR_CMP_LE : op; break;
    default: break;
    }
    switch (op) {
    case IR_CMP_LT: return is_unsigned ? CC_B  : CC_L;
    case IR_CMP_LE: return is_unsigned ? CC_BE : CC_LE;
    case IR_CMP_GT: return is_unsigned ? CC_A  : CC_G;
    default:        return is_unsigned ? CC_AE : CC_GE;
    }
}

/* TEST for an IR_BIT_AND whose result is compared with zero */
static void emit_test_and(Gen *g, const IRInstr *and)
{
    const IROper *a = &and->src1, *b = &and->src2;
    bool wide = and->dest.size == 8;
    if (a->kind == OPER_IMM || (reg_of(g, a) != NO_REG && b->kind != OPER_IMM)) {
        const IROper *t = a; a = b; b = t;
    }
    if (b->kind == OPER_IMM && b->imm >= 0 && b->imm <= 0xFFFFFFFFLL)
        asm_test_imm(g->cb, use_rm(g, a, wide), (int32_t)b->imm, false);
    else if (fits_imm(b, wide))
        asm_test_imm(g->cb, use_rm(g, a, wide), (int32_t)b->imm, wide);
    else
        asm_test(g->cb, use_rm(g, a, wide), use_reg(g, b), wide);
}

/* Set the flags for comparison k and the condition that stands for true */
static void emit_compare(Gen *g, int k)
{
    const IRInstr *ins = &g->fn->instrs[k];
    static const IROper zero = { OPER_IMM, 8, { .imm = 0 } };
    const IROper *a = &ins->src1, *b = &ins->src2;
    bool     wide = a->size == 8, swapped = false;
    IROpcode op   = ins->op;
    if (op == IR_LOG_NOT) {
        op = IR_CMP_EQ;
        b  = &zero;
    }
    int part = g->info[k].part;
    if (part >= 0 && g->fn->instrs[part].op == IR_BIT_AND) {
        emit_test_and(g, &g->fn->instrs[g->info[k].part]);
        g->cc = condition(op, false, false);
        return;
    }
    if (a->kind == OPER_IMM && b->kind != OPER_IMM) {
        const IROper *t = a; a = b; b = t;
        swapped = true;
    }
    g->cc = condition(op, ins->extra != 0, swapped);

    RM x = use_rm(g, a, wide);
    if (fits_imm(b, wide)) {
        if (b->imm == 0 && !x.is_mem) asm_test(g->cb, x, x.reg, wide);
        else asm_alu_imm(g->cb, ALU_CMP, x, (int32_t)b->imm, wide ? 8 : 4);
    } else if (x.is_mem) {
        asm_alu_store(g->cb, ALU_CMP, x, use_reg(g, b), wide);
    } else {
        asm_alu(g->cb, ALU_CMP, x.reg, use_rm(g, b, wide), wide);
    }
}

static bool compare_reads(const Gen *g, int k, int reg)
{
    for (; k >= 0; k = g->info[k].part) {
        const IRInstr *ins = &g->fn->instrs[k];
        if (reg_of(g, &ins->src1) == reg || reg_of(g, &ins->src2) == reg)
            return true;
    }
    return false;
}

static void gen_compare(Gen *g, const IRInstr *ins)
{
    if (g->info[g->cur].drop & DROP_DEST) {     /* only the flags are needed */
        emit_compare(g, g->cur);
        return;
    }
    int d = reg_of(g, &ins->dest);
    bool cleared = d != NO_REG && !compare_reads(g, g->cur, d) &&
                   !g->info[g->cur].keep_flags;
    if (cleared) asm_mov_imm(g->cb, d, 0, false);
    emit_compare(g, g->cur);
    if (d == NO_REG) d = dest_reg(g, ins, true);
    asm_setcc(g->cb, g->cc, d);
    if (!cleared) asm_extend(g->cb, d, rm_reg(d), 1, false, false);
    finish(g, ins, d);
}

/* Bring the condition of a jump or a conditional move into the flags */
static CondCode emit_condition(Gen *g, const IROper *value, int dropped)
{
    int part = g->info[g->cur].part;
    if (part >= 0 && g->fn->instrs[part].op == IR_BIT_AND) {
        emit_test_and(g, &g->fn->instrs[part]);
        return CC_NE;
    }
    if (part >= 0 && !is_load(g->fn->instrs[part].op)) emit_compare(g, part);
    const IRInstr *load = loaded_by(g, value);
    if (load && dropped == DROP_SRC1) {
        asm_alu_imm(g->cb, ALU_CMP, access_mem(g, load), 0, load->dest.size);
        return CC_NE;
    }
    if (g->info[g->cur].drop & dropped) return g->cc;

    bool wide = value->size == 8;
    RM x = use_rm(g, value, wide);
    if (x.is_mem) asm_alu_imm(g->cb, ALU_CMP, x, 0, wide ? 8 : 4);
    else          asm_test(g->cb, x, x.reg, wide);
    return CC_NE;
}

/* if (src2 != 0) dest = src1 */
static void gen_cmov(Gen *g, const IRInstr *ins)
{
    bool wide = ins->dest.size == 8;
    RM from = use_rm(g, &ins->src1, wide);
    int d = reg_of(g, &ins->dest);
    if (d == NO_REG) {
        d = scratch(g, true);
        load_into(g, d, &ins->dest);
    }
    CondCode cc = emit_condition(g, &ins->src2, DROP_SRC2);
    asm_cmov(g->cb, cc, d, from, wide);
    finish(g, ins, d);
}

/* First instruction from i on that needs machine code.  Copies between two
 * temps that ended up in the same place do not. */
static int next_code(const Gen *g, int i)
{
    for (; i < g->fn->instr_count; i++) {
        const IRInstr *ins = &g->fn->instrs[i];
        if (g->info[i].at != i || ins->op == IR_LABEL) continue;
        if (ins->op == IR_MOV && (same_reg(g, &ins->dest, &ins->src1) ||
                                  same_slot(g, ins, &ins->src1)))
            continue;
        break;
    }
    return i;
}

/* Where does a jump to the label end up, if it leads to other jumps? */
static int jump_target(const Gen *g, int label)
{
    for (int hops = 0; hops < 16; hops++) {
        int i = next_code(g, g->label_at[label]);
        if (i >= g->fn->instr_count || g->fn->instrs[i].op != IR_JMP) break;
        label = g->fn->instrs[i].dest.label_id;
    }
    return label;
}

/* Does the code after instruction i start at the label? */
static bool falls_into(const Gen *g, int i, int label)
{
    return next_code(g, i + 1) == next_code(g, g->label_at[label]);
}

static void gen_jump(Gen *g, int label)
{
    label = jump_target(g, label);
    if (!falls_into(g, g->cur, label)) emit_jump(g, label);
}

static void gen_branch(Gen *g, const IRInstr *ins)
{
    bool if_zero = ins->op == IR_JZ;
    int  label   = jump_target(g, ins->dest.label_id);
    if (ins->src1.kind == OPER_IMM) {
        if ((ins->src1.imm == 0) == if_zero) gen_jump(g, label);
        return;
    }
    if (falls_into(g, g->cur, label)) return;

    /* A jump over a jump: the opposite condition needs only one */
    int next = next_code(g, g->cur + 1);
    if (next < g->fn->instr_count && g->fn->instrs[next].op == IR_JMP &&
        falls_into(g, next, label)) {
        bool labelled = false;
        for (int i = g->cur + 1; i < next; i++)
            labelled |= g->fn->instrs[i].op == IR_LABEL;
        if (!labelled) {
            label   = jump_target(g, g->fn->instrs[next].dest.label_id);
            if_zero = !if_zero;
            g->skip = next;
        }
    }
    CondCode cc = emit_condition(g, &ins->src1, DROP_SRC1);
    emit_branch(g, if_zero ? cc ^ 1 : cc, label);
}

/* ═════════════════════════════════════════════════════════════
 * Memory
 * ═════════════════════════════════════════════════════════════ */

static void gen_load(Gen *g, const IRInstr *ins, RM from, int size, bool sign)
{
    g->spare = NO_REG;
    int d = dest_reg(g, ins, true);
    asm_extend(g->cb, d, from, size, sign, ins->dest.size == 8);
    finish(g, ins, d);
}

static void gen_mov(Gen *g, const IRInstr *ins)
{
    const IROper *v = &ins->src1;
    if (same_reg(g, &ins->dest, v) || same_slot(g, ins, v)) return;
    if (in_slot(g, &ins->dest)) {
        int size = g->ra.wide[ins->dest.temp_id] ? 8 : 4;
        store_value(g, slot_mem(g, ins->dest.temp_id), v, size);
        return;
    }
    if (ins->dest.kind == OPER_TEMP) load_into(g, reg_of(g, &ins->dest), v);
}

static void gen_lea(Gen *g, const IRInstr *ins)
{
    spare_dest(g, ins, &ins->src1, &ins->src2);
    RM m = address(g, &ins->src1, &ins->src2, index_scale(ins), ins->disp);
    g->spare = NO_REG;
    int d = dest_reg(g, ins, true);
    if (m.index == NO_REG && m.disp == 0) {
        if (d != m.reg) asm_mov(g->cb, d, m.reg, true);
    } else {
        asm_lea(g->cb, d, m, true);
    }
    finish(g, ins, d);
}

static void gen_convert(Gen *g, const IRInstr *ins)
{
    int from = ins->op == IR_TRUNC ? 4 : ins->extra;
    const IROper  *v    = &ins->src1;
    const IRInstr *load = loaded_by(g, v);
    RM x = load          ? access_mem(g, load)
         : in_slot(g, v) ? slot_mem(g, v->temp_id)
                         : rm_reg(use_reg(g, v));
    gen_load(g, ins, x, from, ins->op == IR_SEXT);
}

static void gen_store(Gen *g, const IRInstr *ins, const IROper *value)
{
    int k = g->info[g->cur].part;
    if (k < 0) {
        int size = ins->op == IR_STORE_VAR ? ins->dest.size : elem_size(ins);
        store_value(g, access_mem(g, ins), value, size);
        return;
    }
    /* Change what is there */
    const IRInstr *op    = &g->fn->instrs[k];
    const IROper  *other = g->info[k].drop & DROP_SRC1 ? &op->src2 : &op->src1;
    AluOp alu = op->op == IR_ADD     ? ALU_ADD : op->op == IR_SUB    ? ALU_SUB
              : op->op == IR_BIT_AND ? ALU_AND : op->op == IR_BIT_OR ? ALU_OR
                                                                     : ALU_XOR;
    bool wide = op->dest.size == 8;
    RM   m    = access_mem(g, ins);
    if (other->kind == OPER_IMM)
        asm_alu_imm(g->cb, alu, m, (int32_t)other->imm, wide ? 8 : 4);
    else
        asm_alu_store(g->cb, alu, m, use_reg(g, other), wide);
}

/* Blocks up to this size are copied and cleared with single moves */
#define INLINE_COPY 128

/* Sizes of the moves for a block: 8 bytes as long as possible.  The last one
 * may overlap the one before. */
static int next_piece(int size, int *at)
{
    int left = size - *at;
    int piece = left >= 8 ? 8 : left >= 4 ? 4 : left >= 2 ? 2 : 1;
    if (left < 8 && size >= 8)                    piece = 8;
    else if (left == 3 && size >= 4)              piece = 4;
    if (left < piece) *at = size - piece;
    return piece;
}

static RM moved_by(RM m, int offset)
{
    m.disp += offset;
    return m;
}

static void copy_pieces(Gen *g, RM to, RM from, int size, int tmp)
{
    for (int at = 0, piece; at < size; at += piece) {
        piece = next_piece(size, &at);
        asm_extend(g->cb, tmp, moved_by(from, at), piece, false, false);
        asm_store(g->cb, moved_by(to, at), tmp, piece);
    }
}

static void gen_memcpy(Gen *g, const IRInstr *ins)
{
    CodeBuf *cb = g->cb;
    int  size  = (int)ins->src2.imm;
    bool clear = ins->src1.kind == OPER_IMM;
    if (size <= 0) return;

    if (size <= INLINE_COPY) {
        RM to = address(g, &ins->dest, NULL, 1, 0);
        if (!clear) {
            RM from = address(g, &ins->src1, NULL, 1, 0);
            copy_pieces(g, to, from, size, scratch(g, true));
            return;
        }
        int zero = size > 8 ? scratch(g, true) : NO_REG;
        if (zero != NO_REG) asm_mov_imm(cb, zero, 0, false);
        for (int at = 0, piece; at < size; at += piece) {
            piece = next_piece(size, &at);
            if (zero != NO_REG) asm_store(cb, moved_by(to, at), zero, piece);
            else                asm_store_imm(cb, moved_by(to, at), 0, piece);
        }
        return;
    }

    /* rep movsq / rep stosq: RCX times 8 bytes from RSI, or RAX, to RDI */
    static const int regs[2] = { RDI, RSI };
    const IROper *values[2] = { &ins->dest, &ins->src1 }, *temps[2];
    int targets[2], count = 0, rest = size % 8;
    for (int k = 0; k < (clear ? 1 : 2); k++)
        if (values[k]->kind != OPER_STACK) {
            targets[count] = regs[k];
            temps[count++] = values[k];
        }
    load_registers(g, targets, temps, count);
    for (int k = 0; k < (clear ? 1 : 2); k++)
        if (values[k]->kind == OPER_STACK)
            asm_lea(cb, regs[k], var_mem(g, values[k]->stack_off), true);
    asm_mov_imm(cb, RCX, size / 8, false);
    if (clear) {
        asm_mov_imm(cb, RAX, 0, false);
        asm_rep_stos(cb);
        if (rest) asm_store(cb, rm_mem(RDI, rest - 8), RAX, 8);
    } else {
        asm_rep_movs(cb);
        if (rest) copy_pieces(g, rm_mem(RDI, rest - 8), rm_mem(RSI, rest - 8),
                              8, RCX);
    }
}

/* ═════════════════════════════════════════════════════════════
 * Calls
 * ═════════════════════════════════════════════════════════════ */

static void gen_call(Gen *g, const IRInstr *ins)
{
    const IROper *values[4];
    int regs[4], count = 0;

    for (int i = g->cur - 1; i >= 0; i--) {
        const IRInstr *arg = &g->fn->instrs[i];
        if (arg->op == IR_NOP) continue;
        if (arg->op != IR_ARG) break;
        int index = (int)arg->dest.imm;
        if (index < 4) {
            regs[count]     = arg_regs[index];
            values[count++] = &arg->src1;
            continue;
        }
        RM to = rm_mem(RSP, (index - 4) * 8);
        if (arg->src1.kind == OPER_IMM && fits_i32(arg->src1.imm)) {
            asm_store_imm(g->cb, to, (int32_t)arg->src1.imm, 8);
        } else {
            int r = reg_of(g, &arg->src1);
            if (r == NO_REG) {
                r = scratch(g, false);
                load_into(g, r, &arg->src1);
            }
            asm_store(g->cb, to, r, 8);
            g->taken = 0;
        }
    }
    load_registers(g, regs, values, count);
    emit_call(g, ins->src1.func_name);
    finish(g, ins, RAX);
}

static void gen_write(Gen *g, const IRInstr *ins)
{
    /* The helpers take 64 bits */
    const IROper *v = &ins->src1;
    bool sign = ins->extra == 0;
    if (v->size >= 8) {
        load_into(g, RCX, v);
    } else if (v->kind == OPER_IMM) {
        load_const(g, RCX, sign ? (int32_t)v->imm : (int64_t)(uint32_t)v->imm);
    } else {
        int r = reg_of(g, v);
        if (r == NO_REG) load_into(g, r = RCX, v);
        asm_extend(g->cb, RCX, rm_reg(r), 4, sign, true);
    }
    switch (ins->extra) {
    case 1:  emit_call(g, RT_WRITE_STR);  break;
    case 2:  emit_call(g, RT_WRITE_BOOL); break;
    case 3:  emit_call(g, RT_WRITE_CHAR); break;
    case 4:  emit_call(g, RT_WRITE_U64);  break;
    default: emit_call(g, RT_WRITE_I64);  break;
    }
    if (ins->dest.imm) emit_call(g, RT_WRITE_NL);
}

static void gen_string_call(Gen *g, const IRInstr *ins)
{
    const IROper *values[2] = { &ins->src1, &ins->src2 };
    load_registers(g, arg_regs, values, 2);
    if (ins->op == IR_STR_CONCAT) {
        emit_call(g, RT_STR_CONCAT);
        finish(g, ins, RAX);
        return;
    }
    emit_call(g, RT_STR_EQ);                /* 0 = equal */
    asm_test(g->cb, rm_reg(RAX), RAX, false);
    g->cc = ins->extra ? CC_NE : CC_E;
    if (g->info[g->cur].drop & DROP_DEST) return;
    asm_setcc(g->cb, g->cc, RAX);
    asm_extend(g->cb, RAX, rm_reg(RAX), 1, false, false);
    finish(g, ins, RAX);
}

static void emit_epilogue(Gen *g)
{
    if (g->frame_size)
        asm_alu_imm(g->cb, ALU_ADD, rm_reg(RSP), g->frame_size, 8);
    for (int i = g->saved_count - 1; i >= 0; i--) asm_pop(g->cb, g->saved[i]);
    asm_ret(g->cb);
}

/* ═════════════════════════════════════════════════════════════
 * One IR instruction
 * ═════════════════════════════════════════════════════════════ */

static void gen_instr(Gen *g, int i)
{
    const IRInstr *ins = &g->fn->instrs[i];
    g->cur   = i;
    g->taken = 0;
    g->spare = NO_REG;

    switch (ins->op) {
    case IR_NOP: case IR_ARG:
        break;

    case IR_MOV:
        gen_mov(g, ins);
        break;
    case IR_LOAD_IMM: {
        IRInstr mov = *ins;
        mov.src1.size = mov.dest.size;
        gen_mov(g, &mov);
        break;
    }
    case IR_LOAD_STR: {
        int d = dest_reg(g, ins, false);
        add_reloc(g->ctx, RELOC_RIP_REL32, asm_lea_rip(g->cb, d), NULL,
                  ins->src1.str_idx);
        finish(g, ins, d);
        break;
    }
    case IR_LOAD_VAR:
        gen_load(g, ins, access_mem(g, ins), ins->src1.size, !ins->extra);
        break;
    case IR_STORE_VAR: case IR_STORE_IND:
        gen_store(g, ins, &ins->src1);
        break;
    case IR_FIELD_STORE: case IR_INDEX_STORE:
        gen_store(g, ins, &ins->src2);
        break;

    case IR_ADD:
        if (g->info[i].part >= 0 && !is_load(g->fn->instrs[g->info[i].part].op))
            gen_scaled_add(g, ins);
        else
            gen_alu(g, ins, ALU_ADD);
        break;
    case IR_SUB:     gen_alu(g, ins, ALU_SUB); break;
    case IR_BIT_AND: gen_alu(g, ins, ALU_AND); break;
    case IR_BIT_OR:  gen_alu(g, ins, ALU_OR);  break;
    case IR_BIT_XOR: gen_alu(g, ins, ALU_XOR); break;
    case IR_MUL:     gen_mul(g, ins);   break;
    case IR_DIV:
    case IR_MOD:     gen_div(g, ins);   break;
    case IR_MULHI:   gen_mulhi(g, ins); break;
    case IR_NEG:     gen_neg(g, ins);   break;
    case IR_SHL:
    case IR_SHR:
    case IR_ROL:     gen_shift(g, ins); break;

    case IR_CMP_EQ: case IR_CMP_NE: case IR_CMP_LT: case IR_CMP_LE:
    case IR_CMP_GT: case IR_CMP_GE: case IR_LOG_NOT:
        gen_compare(g, ins);
        break;
    case IR_CMOV:
        gen_cmov(g, ins);
        break;

    case IR_LABEL:
        set_label(g->ctx, ins->dest.label_id, g->cb->len);
        break;
    case IR_JMP:
        if (i != g->skip) gen_jump(g, ins->dest.label_id);
        break;
    case IR_JZ: case IR_JNZ:
        gen_branch(g, ins);
        break;

    case IR_CALL:
        gen_call(g, ins);
        break;
    case IR_RET:
        load_into(g, RAX, &ins->src1);
        emit_epilogue(g);
        break;
    case IR_RET_VOID:
        emit_epilogue(g);
        break;

    case IR_WRITE:
        gen_write(g, ins);
        break;
    case IR_READ:
        emit_call(g, ins->src1.imm == 1 ? RT_READ_LINE
                   : ins->src1.imm == 3 ? RT_READ_FAILED : RT_READ_I64);
        finish(g, ins, RAX);
        break;
    case IR_STR_CONCAT: case IR_STR_EQ:
        gen_string_call(g, ins);
        break;
    case IR_SYSCALL:
        code_u8(g->cb, 0xCC);               /* int3: not supported */
        break;

    case IR_INDEX_LOAD:
        spare_dest(g, ins, &ins->src1, &ins->src2);
        gen_load(g, ins, access_mem(g, ins), elem_size(ins), !(ins->extra & 0x100));
        break;
    case IR_FIELD_LOAD:
        spare_dest(g, ins, &ins->src1, &ins->src1);
        gen_load(g, ins, access_mem(g, ins), elem_size(ins), !(ins->extra & 0x100));
        break;
    case IR_LEA:
        gen_lea(g, ins);
        break;
    case IR_MEMCPY:
        gen_memcpy(g, ins);
        break;

    case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
        gen_convert(g, ins);
        break;

    default:
        x64_error("unhandled IR opcode", ins->op);
    }
}

/* ═════════════════════════════════════════════════════════════
 * Parameters and stack frame
 * ═════════════════════════════════════════════════════════════ */

/* Find out for every parameter how the function uses its variable.  If it is
 * only loaded once at the start, the value goes directly to a temp.  A
 * parameter on the stack of the caller can stay there. */
static void select_params(Gen *g)
{
    const IRFunc *fn = g->fn;
    size_t n = (size_t)fn->param_count;
    int  *refs   = arena_alloc(g->arena, n * sizeof(int));
    int  *load   = arena_alloc(g->arena, n * sizeof(int));
    bool *simple = arena_alloc(g->arena, n * sizeof(bool));
    g->entry      = arena_alloc(g->arena, n * sizeof(EntryTemp));
    g->homes      = arena_alloc(g->arena, n * sizeof(ParamHome));
    g->param_used = arena_alloc(g->arena, n * sizeof(bool));
    if (n == 0) return;
    for (size_t p = 0; p < n; p++) simple[p] = true;

    bool at_start = true;
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (ins->op == IR_LABEL) at_start = false;
        const IROper *ops[] = { &ins->dest, &ins->src1, &ins->src2 };
        for (int k = 0; k < 3; k++) {
            if (ops[k]->kind != OPER_STACK) continue;
            for (int p = 0; p < fn->param_count; p++) {
                const IRParamInfo *pi = &fn->param_info[p];
                int off = ops[k]->stack_off - pi->offset;
                if (off < 0 || off >= pi->size) continue;
                refs[p]++;
                load[p] = at_start && ins->op == IR_LOAD_VAR ? i : -1;
                if (off != 0) simple[p] = false;
            }
        }
    }

    for (int p = 0; p < fn->param_count; p++) {
        const IRParamInfo *pi = &fn->param_info[p];
        if (refs[p] == 0) continue;
        if (refs[p] == 1 && load[p] >= 0 && simple[p]) {
            const IRInstr *ins = &fn->instrs[load[p]];
            EntryTemp e = { ins->dest.temp_id, p, ins->src1.size, ins->extra != 0 };
            g->entry[g->entry_count++] = e;
            g->info[load[p]].at = -1;
        } else if (p >= 4 && simple[p]) {
            ParamHome h = { pi->offset, p };
            g->homes[g->home_count++] = h;
        } else {
            g->param_used[p] = true;
        }
    }
}

/* Registers that instructions overwrite, and space for call arguments */
static void find_clobbers(Gen *g)
{
    for (int i = 0; i < g->fn->instr_count; i++) {
        const IRInstr *ins  = &g->fn->instrs[i];
        InstrInfo     *info = &g->info[i];
        if (info->at < 0) continue;
        switch (ins->op) {
        case IR_CALL:
            if (ins->src2.imm > 4)
                g->call_area = AXIS_MAX(g->call_area, (int)(ins->src2.imm - 4) * 8);
            __attribute__((fallthrough));
        case IR_WRITE: case IR_READ: case IR_STR_CONCAT: case IR_STR_EQ:
        case IR_SYSCALL:
            info->clobber = CALLER_SAVED;
            g->makes_calls = true;
            break;
        case IR_DIV: case IR_MOD:
            info->clobber = REG_BIT(RAX) | REG_BIT(RDX);
            g->makes_calls = true;          /* for a division by zero */
            break;
        case IR_MULHI:
            info->clobber = REG_BIT(RAX) | REG_BIT(RDX);
            break;
        case IR_SHL: case IR_SHR:
            if (ins->src2.kind != OPER_IMM) info->clobber = REG_BIT(RCX);
            break;
        case IR_MEMCPY:
            if (ins->src2.imm > INLINE_COPY)
                info->clobber = REG_BIT(RCX) | REG_BIT(RDI) |
                    (ins->src1.kind == OPER_IMM ? REG_BIT(RAX) : REG_BIT(RSI));
            break;
        default:
            break;
        }
    }
}

static void layout_frame(Gen *g)
{
    const IRFunc *fn = g->fn;
    int      vars = 0;
    uint32_t used = g->ra.used;
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (g->info[i].at < 0) continue;
        used |= g->info[i].clobber;
        const IROper *ops[] = { &ins->dest, &ins->src1, &ins->src2 };
        for (int k = 0; k < 3; k++) {
            if (ops[k]->kind != OPER_STACK || -ops[k]->stack_off <= vars) continue;
            bool at_home = false;
            for (int h = 0; h < g->home_count; h++)
                at_home |= g->homes[h].stack_off == ops[k]->stack_off;
            if (!at_home) vars = -ops[k]->stack_off;
        }
    }
    for (int p = 0; p < fn->param_count; p++)
        if (g->param_used[p]) vars = AXIS_MAX(vars, -fn->param_info[p].offset);

    g->saved_count = 0;
    for (int r = 0; r < REG_COUNT; r++)
        if (used & CALLEE_SAVED & REG_BIT(r)) g->saved[g->saved_count++] = r;

    g->frame_size = g->call_area + g->ra.slot_count * 8 + AXIS_ALIGN(vars, 8);
    /* The call that led here has put 8 bytes on an aligned stack */
    if (g->makes_calls && (incoming_args(g) & 15)) g->frame_size += 8;
}

/* Bring parameters in registers to the width that their temps have */
static void extend_params(Gen *g)
{
    for (int i = 0; i < g->entry_count; i++) {
        const EntryTemp *e = &g->entry[i];
        bool wide = g->ra.wide[e->temp];
        if (e->index < 4 && (e->size < 4 || (e->size == 4 && wide)))
            asm_extend(g->cb, arg_regs[e->index], rm_reg(arg_regs[e->index]), e->size,
                       !e->is_unsigned, wide);
    }
}

/* Can the operand be used without a prologue? */
static bool is_early_value(const Gen *g, const IROper *op)
{
    if (op->kind == OPER_IMM) return op->imm == (int32_t)op->imm;
    for (int i = 0; op->kind == OPER_TEMP && i < g->entry_count; i++)
        if (g->entry[i].temp == op->temp_id) return g->entry[i].index < 4;
    return false;
}

static bool is_early_return(const Gen *g, int i)
{
    if (i >= g->fn->instr_count) return false;
    const IRInstr *ins = &g->fn->instrs[i];
    return ins->op == IR_RET_VOID ||
           (ins->op == IR_RET && is_early_value(g, &ins->src1));
}

/* Is there a label between two instructions that jumps lead to?  One jump to
 * the label 'known' does not count. */
static bool is_entered(const Gen *g, int from, int to, int known)
{
    for (int l = from; l < to; l++) {
        if (g->fn->instrs[l].op != IR_LABEL) continue;
        int label = g->fn->instrs[l].dest.label_id;
        if (g->jumps_to[label] > (label == known)) return true;
    }
    return false;
}

/* If the code from 'start' on is "if (condition) return value;" with nothing
 * but parameters and constants, write it.  Returns where the rest starts, or
 * 'start' if it is something else.  *skipped is the label after the return that
 * was written before, whose jump is gone, or -1. */
static int emit_early_return(Gen *g, int start, int *skipped)
{
    const IRFunc *fn = g->fn;
    int compare = next_code(g, start);
    if (compare >= fn->instr_count || is_entered(g, start, compare, *skipped))
        return start;
    const IRInstr *cmp = &fn->instrs[compare];
    int i = compare;
    if (g->table_count > 0 && g->table_at[i] != NO_TABLE) return start;
    if (ir_is_cmp(cmp->op)) {
        i = next_code(g, compare + 1);
        if (i >= fn->instr_count || !(g->info[compare].drop & DROP_DEST) ||
            !(g->info[i].drop & DROP_SRC1) || g->info[compare].part >= 0 ||
            (cmp->src1.kind == OPER_IMM && cmp->src2.kind == OPER_IMM) ||
            !is_early_value(g, &cmp->src1) || !is_early_value(g, &cmp->src2))
            return start;
    } else if (cmp->src1.kind == OPER_IMM || !is_early_value(g, &cmp->src1)) {
        return start;
    }
    const IRInstr *branch = &fn->instrs[i];
    if ((branch->op != IR_JZ && branch->op != IR_JNZ) || g->info[i].part >= 0 ||
        is_entered(g, compare, i, -1))
        return start;

    /* The return comes right after the jump, or the jump leads to it */
    int  ret = next_code(g, i + 1), rest;
    bool if_jump = false;
    if (is_early_return(g, ret) && !is_entered(g, i + 1, ret, -1) &&
        falls_into(g, ret, branch->dest.label_id)) {
        rest = ret + 1;
    } else {
        ret     = next_code(g, g->label_at[branch->dest.label_id]);
        rest    = i + 1;
        if_jump = true;
        if (!is_early_return(g, ret) || g->ctx->opt_level > 3) return start;
    }

    /* The parameters are still where the caller has put them */
    int *reg   = arena_alloc(g->arena, ((size_t)g->entry_count + 1) * sizeof(int));
    int *slot  = arena_alloc(g->arena, ((size_t)g->entry_count + 1) * sizeof(int));
    int  saved = g->saved_count, frame = g->frame_size;
    for (int e = 0; e < g->entry_count; e++) {
        int t = g->entry[e].temp;
        reg[e]  = g->ra.reg[t];
        slot[e] = g->ra.slot[t];
        if (g->entry[e].index >= 4) continue;
        g->ra.reg[t]  = arg_regs[g->entry[e].index];
        g->ra.slot[t] = -1;
    }
    g->saved_count = g->frame_size = 0;

    g->taken = 0;
    g->cur   = compare;
    if (compare != i) emit_compare(g, compare);
    g->cur = i;
    int      label = g->end_label++;
    CondCode cc    = emit_condition(g, &branch->src1, DROP_SRC1);
    emit_branch(g, (branch->op == IR_JZ) != if_jump ? cc ^ 1 : cc, label);
    g->cur = ret;
    if (fn->instrs[ret].op == IR_RET) load_into(g, RAX, &fn->instrs[ret].src1);
    emit_epilogue(g);
    set_label(g->ctx, label, g->cb->len);

    *skipped = if_jump ? -1 : branch->dest.label_id;
    g->saved_count = saved;
    g->frame_size  = frame;
    for (int e = 0; e < g->entry_count; e++) {
        g->ra.reg[g->entry[e].temp]  = reg[e];
        g->ra.slot[g->entry[e].temp] = slot[e];
    }
    return rest;
}

static void emit_prologue(Gen *g)
{
    CodeBuf      *cb = g->cb;
    const IRFunc *fn = g->fn;
    for (int i = 0; i < g->saved_count; i++) asm_push(cb, g->saved[i]);
    if (g->frame_size)
        asm_alu_imm(cb, ALU_SUB, rm_reg(RSP), g->frame_size, 8);

    /* Parameters that stay in their variables */
    for (int p = 0; p < fn->param_count; p++) {
        const IRParamInfo *pi = &fn->param_info[p];
        if (!g->param_used[p]) continue;
        int from = p < 4 ? arg_regs[p] : R10;
        if (p >= 4)
            asm_extend(cb, from, incoming_arg(g, p), 8, false, true);
        asm_store(cb, rm_mem(RSP, g->frame_size + pi->offset), from, pi->size);
    }

    /* Parameters in temps.  First what does not change other registers, then
     * the exchange of registers, then loads from the stack. */
    int  to[4], from[4], count = 0;
    bool wides[4];
    for (int i = 0; i < g->entry_count; i++) {
        const EntryTemp *e = &g->entry[i];
        int  reg  = g->ra.reg[e->temp];
        bool wide = g->ra.wide[e->temp];
        if (e->index >= 4 && reg != NO_REG) continue;
        int r = e->index < 4 ? arg_regs[e->index] : RAX;
        if (e->index >= 4)
            asm_extend(cb, r, incoming_arg(g, e->index), e->size, !e->is_unsigned,
                       wide);
        if (reg == NO_REG) {
            asm_store(cb, slot_mem(g, e->temp), r, wide ? 8 : 4);
        } else {
            to[count]      = reg;
            from[count]    = r;
            wides[count++] = wide;
        }
    }
    move_registers(g, to, from, wides, count);
    for (int i = 0; i < g->entry_count; i++) {
        const EntryTemp *e = &g->entry[i];
        if (e->index >= 4 && g->ra.reg[e->temp] != NO_REG)
            asm_extend(cb, g->ra.reg[e->temp], incoming_arg(g, e->index), e->size,
                       !e->is_unsigned, g->ra.wide[e->temp]);
    }
}

/* ═════════════════════════════════════════════════════════════
 * Jump tables
 *
 * A match, or a chain of "when x == 1: ... else: when x == 2: ...", is a row of
 * tests.  Nothing else leads to the later ones.  So the first one can do the
 * work of all: it jumps through a table, and the others need no code.  The
 * register allocator does not have to know, because every way through the table
 * is a way through the tests as well.
 * ═════════════════════════════════════════════════════════════ */

/* A test: if value == constant, go one way, else the other */
typedef struct {
    int     compare, branch;    /* the instructions, may be the same */
    IROper  value;
    int64_t constant;
    bool    jumps_if_equal;
} Test;

/* The next instruction that is not a label */
static int next_instr(const Gen *g, int i)
{
    while (i < g->fn->instr_count &&
           (g->info[i].at != i || g->fn->instrs[i].op == IR_LABEL))
        i++;
    return i;
}

static bool read_test(const Gen *g, const int *uses, int i, Test *t)
{
    const IRFunc *fn = g->fn;
    if (i >= fn->instr_count) return false;
    int compare = i, branch = i;
    if (fn->instrs[i].op == IR_CMP_EQ || fn->instrs[i].op == IR_CMP_NE)
        branch = next_instr(g, i + 1);
    else if (g->info[i].part >= 0)
        compare = g->info[i].part;
    if (branch >= fn->instr_count) return false;

    const IRInstr *cmp = &fn->instrs[compare], *jump = &fn->instrs[branch];
    if (jump->op != IR_JZ && jump->op != IR_JNZ) return false;
    t->compare        = compare;
    t->branch         = branch;
    t->value          = cmp->src1;
    t->constant       = 0;
    t->jumps_if_equal = jump->op == IR_JZ;
    if (t->value.kind != OPER_TEMP) return false;
    if (compare == branch) return !(g->info[branch].drop & DROP_SRC1);

    t->constant = cmp->src2.imm;
    if (cmp->op == IR_CMP_EQ) t->jumps_if_equal = !t->jumps_if_equal;
    return (cmp->op == IR_CMP_EQ || cmp->op == IR_CMP_NE) &&
           cmp->src2.kind == OPER_IMM && t->constant == (int32_t)t->constant &&
           (g->info[compare].drop & DROP_DEST) && g->info[compare].part < 0 &&
           is_temp(&jump->src1, cmp->dest.temp_id) && uses[cmp->dest.temp_id] == 1;
}

/* The instruction that follows if the test fails, if nothing else leads to it,
 * or -1 */
static int after_test(const Gen *g, const Test *t)
{
    const IRFunc *fn = g->fn;
    if (t->jumps_if_equal) {
        int next = next_instr(g, t->branch + 1);
        return is_entered(g, t->branch + 1, next, 0) ? -1 : next;
    }
    int at = g->label_at[fn->instrs[t->branch].dest.label_id];
    if (at < t->branch || g->jumps_to[fn->instrs[at].dest.label_id] != 1) return -1;
    int next = next_instr(g, at), before = at;
    if (is_entered(g, at + 1, next, 0)) return -1;
    while (before > 0 && (g->info[before].at != before ||
                          fn->instrs[before].op == IR_LABEL)) {
        if (before != at && is_entered(g, before, before + 1, 0)) return -1;
        before--;
    }
    IROpcode op = fn->instrs[before].op;
    return op == IR_JMP || op == IR_RET || op == IR_RET_VOID ? next : -1;
}

/* The CPU predicts a row of tests so well that a table is only faster if there
 * are many of them (measured: the same speed with 24) */
#define MIN_TABLE_TESTS 32

static bool wants_table(const Gen *g, int tests, int64_t entries)
{
    if (g->ctx->opt_level > 3)              /* -Os: is it smaller? */
        return 30 + 4 * entries < 6 * (int64_t)tests;
    return tests >= MIN_TABLE_TESTS && entries <= 4 * (int64_t)tests;
}

static int label_behind(Gen *g, int i)
{
    if (g->label_after[i] < 0) g->label_after[i] = g->end_label++;
    return g->label_after[i];
}

static void make_table(Gen *g, const Test *tests, int count, int64_t low, int64_t high)
{
    size_t instrs = (size_t)g->fn->instr_count;
    if (g->table_count == 0) {
        g->tables      = arena_alloc(g->arena, (instrs / 4 + 1) * sizeof(JumpTable));
        g->table_at    = arena_alloc(g->arena, instrs * sizeof(int));
        g->label_after = arena_alloc(g->arena, instrs * sizeof(int));
        for (size_t i = 0; i < instrs; i++) {
            g->table_at[i]    = NO_TABLE;
            g->label_after[i] = -1;
        }
    }
    JumpTable *table = &g->tables[g->table_count];
    *table = (JumpTable){ .value = tests[0].value, .low = low,
                          .count = (int)(high - low + 1), .label = g->end_label++ };
    table->labels = arena_alloc(g->arena, (size_t)table->count * sizeof(int));

    const Test *last = &tests[count - 1];
    table->other = last->jumps_if_equal ? label_behind(g, last->branch)
                 : g->fn->instrs[last->branch].dest.label_id;
    for (int k = 0; k < table->count; k++) table->labels[k] = table->other;
    /* The first test of a constant counts */
    for (int k = count - 1; k >= 0; k--) {
        table->labels[tests[k].constant - low] =
            tests[k].jumps_if_equal ? g->fn->instrs[tests[k].branch].dest.label_id
                                    : label_behind(g, tests[k].branch);
        g->table_at[tests[k].compare] = g->table_at[tests[k].branch] = IN_TABLE;
    }
    g->table_at[tests[0].branch] = g->table_count++;
}

static void find_tables(Gen *g)
{
    const IRFunc *fn = g->fn;
    int branches = 0;
    for (int i = 0; i < fn->instr_count; i++)
        branches += fn->instrs[i].op == IR_JZ || fn->instrs[i].op == IR_JNZ;
    if (branches < MIN_TABLE_TESTS / 2) return;

    int  *uses  = opt_count_uses(fn);
    bool *seen  = arena_alloc(g->arena, (size_t)fn->instr_count * sizeof(bool));
    Test *tests = arena_alloc(g->arena, (size_t)branches * sizeof(Test));
    memset(seen, 0, (size_t)fn->instr_count * sizeof(bool));
    for (int i = 0; i < fn->instr_count; i++) {
        int count = 0;
        int64_t low = 0, high = 0;
        for (int at = g->info[i].at == i ? i : -1; at >= 0; ) {
            Test *t = &tests[count];
            if (seen[at] || !read_test(g, uses, at, t)) break;
            if (count > 0 && (t->value.temp_id != tests[0].value.temp_id ||
                              t->value.size != tests[0].value.size))
                break;
            low  = count == 0 ? t->constant : AXIS_MIN(low, t->constant);
            high = count == 0 ? t->constant : AXIS_MAX(high, t->constant);
            count++;
            seen[t->branch] = true;
            if (t->compare != t->branch && g->info[t->compare].at == t->compare)
                seen[t->compare] = true;
            at = after_test(g, t);
        }
        /* The CPU cannot add 2^31 to 64 bits in one instruction */
        if (count > 0 && low > INT32_MIN && wants_table(g, count, high - low + 1))
            make_table(g, tests, count, low, high);
    }
    free(uses);
}

static void gen_table_jump(Gen *g, JumpTable *table)
{
    CodeBuf *cb = g->cb;
    bool wide  = table->value.size == 8;
    int  value = use_reg(g, &table->value), index = value;
    int  base  = scratch(g, true), entry = scratch(g, true);
    if (table->low != 0) {
        index = entry;
        asm_lea(cb, index, rm_mem(value, (int)-table->low), wide);
    }
    asm_alu_imm(cb, ALU_CMP, rm_reg(index), table->count - 1, wide ? 8 : 4);
    emit_branch(g, CC_A, table->other);
    table->used_at = asm_lea_rip(cb, base);
    RM from = { true, base, index, 4, 0 };
    asm_extend(cb, entry, from, 4, true, true);
    asm_alu(cb, ALU_ADD, entry, rm_reg(base), true);
    asm_jmp_reg(cb, entry);
}

/* Write the tables when all code is in its final place */
static void fill_tables(Gen *g)
{
    for (int t = 0; t < g->table_count; t++) {
        const JumpTable *table = &g->tables[t];
        int start = moved_offset(g, g->ctx->label_offsets[table->label]);
        int next  = moved_offset(g, table->used_at + 4);
        code_patch32(g->cb, next - 4, (uint32_t)(start - next));
        for (int k = 0; k < table->count; k++) {
            int to = moved_offset(g, g->ctx->label_offsets[table->labels[k]]);
            code_patch32(g->cb, start + 4 * k, (uint32_t)(to - start));
        }
    }
}

/* ═════════════════════════════════════════════════════════════
 * One function
 * ═════════════════════════════════════════════════════════════ */

/* Find the labels, and those that something further down jumps back to */
static bool *find_labels(Gen *g)
{
    const IRFunc *fn = g->fn;
    int max = -1;
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op == IR_LABEL)
            max = AXIS_MAX(max, fn->instrs[i].dest.label_id);
    g->end_label = max + 1;

    g->label_at = arena_alloc(g->arena, (size_t)(max + 1) * sizeof(int));
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op == IR_LABEL)
            g->label_at[fn->instrs[i].dest.label_id] = i;

    g->jumps_to = arena_alloc(g->arena, (size_t)(max + 1) * sizeof(int));
    for (int l = 0; l <= max; l++) g->jumps_to[l] = 0;
    for (int i = 0; i < fn->instr_count; i++)
        if (fn->instrs[i].op == IR_JMP || fn->instrs[i].op == IR_JZ ||
            fn->instrs[i].op == IR_JNZ)
            g->jumps_to[fn->instrs[i].dest.label_id]++;

    bool *head = arena_alloc(g->arena, (size_t)(max + 1) * sizeof(bool));
    for (int i = 0; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if ((ins->op == IR_JMP || ins->op == IR_JZ || ins->op == IR_JNZ) &&
            g->label_at[ins->dest.label_id] < i)
            head[ins->dest.label_id] = true;
    }
    return head;
}

static void emit_body(Gen *g, const bool *loop_head)
{
    const IRFunc *fn = g->fn;
    int first_end_label = g->end_label;
    g->retry          = false;
    g->div_zero_label = -1;
    g->neg_div_count  = 0;
    g->skip           = -1;
    extend_params(g);

    /* Calls that return at once do not need to save registers */
    int start = 0;
    if (g->ctx->opt_level > 0 && (g->saved_count > 0 || g->frame_size > 0)) {
        int skipped = -1;
        for (int round = 0, next; round < 4; round++, start = next) {
            next = emit_early_return(g, start, &skipped);
            if (next == start) break;
        }
    }
    emit_prologue(g);

    for (int i = start; i < fn->instr_count; i++) {
        const IRInstr *ins = &fn->instrs[i];
        if (g->info[i].at != i) continue;
        if (g->table_count > 0 && g->table_at[i] != NO_TABLE) {
            g->cur   = i;
            g->taken = 0;
            g->spare = NO_REG;
            if (g->table_at[i] != IN_TABLE)
                gen_table_jump(g, &g->tables[g->table_at[i]]);
            if (g->label_after[i] >= 0)
                set_label(g->ctx, g->label_after[i], g->cb->len);
            continue;
        }
        if (aligns_code(g->ctx) && ins->op == IR_LABEL &&
            loop_head[ins->dest.label_id])
            emit_align(g, 16);
        gen_instr(g, i);
    }
    /* Only code that never returns can end without a return */
    if (fn->instr_count == 0 ||
        (fn->instrs[fn->instr_count - 1].op != IR_RET &&
         fn->instrs[fn->instr_count - 1].op != IR_RET_VOID &&
         fn->instrs[fn->instr_count - 1].op != IR_JMP))
        emit_epilogue(g);

    emit_neg_divisions(g);
    if (g->div_zero_label >= 0) {
        set_label(g->ctx, g->div_zero_label, g->cb->len);
        emit_call(g, RT_DIV_ZERO);
    }
    for (int t = 0; t < g->table_count; t++) {
        if (t == 0) emit_align(g, 4);
        set_label(g->ctx, g->tables[t].label, g->cb->len);
        for (int k = 0; k < g->tables[t].count; k++) code_u32(g->cb, 0);
    }
    g->end_label = first_end_label;
}

static void gen_function(X64Ctx *ctx, const IRFunc *fn, Arena *arena)
{
    if (ctx->func_count >= ctx->func_cap) {
        ctx->func_cap = ctx->func_cap ? ctx->func_cap * 2 : 16;
        ctx->funcs = (X64Func *)xrealloc(ctx->funcs, (size_t)ctx->func_cap *
                                                     sizeof(X64Func));
    }
    if (aligns_code(ctx))
        asm_nop(&ctx->code, -ctx->code.len & 15);

    Gen g = { .ctx = ctx, .cb = &ctx->code, .fn = fn, .arena = arena };
    int start = ctx->code.len;
    g.first_reloc = ctx->reloc_count;
    g.info = arena_alloc(arena, (size_t)fn->instr_count * sizeof(InstrInfo));
    for (int i = 0; i < fn->instr_count; i++) {
        g.info[i].at   = fn->instrs[i].op == IR_NOP ? -1 : i;
        g.info[i].part = -1;
    }
    /* A call reads its arguments itself */
    for (int i = fn->instr_count - 1, call = -1; i >= 0; i--) {
        if (fn->instrs[i].op == IR_ARG)      g.info[i].at = call;
        else if (fn->instrs[i].op != IR_NOP) call = i;
    }
    const bool *loop_head = find_labels(&g);
    select_params(&g);
    select_parts(&g);
    if (ctx->opt_level > 0) find_tables(&g);
    find_clobbers(&g);

    regalloc_prepare(&g.ra, fn, g.info, g.entry, g.entry_count, arena);
    for (int round = 0;; round++) {
        /* Still not enough after a few rounds: be more generous */
        for (int i = 0; round == 6 && i < fn->instr_count; i++)
            g.info[i].reserve |= REG_BIT(R9) | REG_BIT(R10) | REG_BIT(R11);
        regalloc_assign(&g.ra);
        layout_frame(&g);
        emit_body(&g, loop_head);
        if (!g.retry) break;
        ctx->code.len    = start;
        ctx->reloc_count = g.first_reloc;
        g.fixup_count    = 0;
    }
    relax_jumps(&g);
    fill_tables(&g);
    regalloc_free(&g.ra);
    free(g.fixups);
    free(g.neg_divs);
    arena_reset(arena);

    X64Func *xf = &ctx->funcs[ctx->func_count++];
    xf->name        = fn->name;
    xf->text_offset = start;
    xf->text_size   = ctx->code.len - start;
    xf->stack_size  = g.frame_size;
}

/* ═════════════════════════════════════════════════════════════
 * Calls between functions
 * ═════════════════════════════════════════════════════════════ */

static uint32_t hash_name(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

/* Fill in the calls of functions in this program and keep the relocations
 * for runtime helpers and strings, which the PE and ELF writers handle. */
static void resolve_calls(X64Ctx *ctx)
{
    int size = 16;
    while (size < ctx->func_count * 2) size *= 2;
    int *table = (int *)xcalloc((size_t)size, sizeof(int));  /* index + 1 */
    for (int i = 0; i < ctx->func_count; i++) {
        uint32_t h = hash_name(ctx->funcs[i].name);
        while (table[h & (uint32_t)(size - 1)]) h++;
        table[h & (uint32_t)(size - 1)] = i + 1;
    }

    int kept = 0;
    for (int i = 0; i < ctx->reloc_count; i++) {
        Reloc *r = &ctx->relocs[i];
        const X64Func *target = NULL;
        if (r->kind == RELOC_REL32) {
            uint32_t h = hash_name(r->target_sym);
            for (int f; (f = table[h & (uint32_t)(size - 1)]) && !target; h++)
                if (strcmp(ctx->funcs[f - 1].name, r->target_sym) == 0)
                    target = &ctx->funcs[f - 1];
        }
        if (target)
            code_patch32(&ctx->code, r->offset,
                         (uint32_t)(target->text_offset - (r->offset + 4)));
        else
            ctx->relocs[kept++] = *r;
    }
    ctx->reloc_count = kept;
    free(table);
}

/* ═════════════════════════════════════════════════════════════
 * Public API
 * ═════════════════════════════════════════════════════════════ */

static int rdata_add_string(X64Ctx *ctx, const char *s)
{
    int size = (int)strlen(s) + 1;
    while (ctx->rdata_len + size > ctx->rdata_cap) {
        ctx->rdata_cap *= 2;
        ctx->rdata = (uint8_t *)xrealloc(ctx->rdata, (size_t)ctx->rdata_cap);
    }
    int offset = ctx->rdata_len;
    memcpy(&ctx->rdata[offset], s, (size_t)size);
    ctx->rdata_len += size;
    return offset;
}

void x64_codegen(X64Ctx *ctx, const IRProgram *ir, Arena *arena)
{
    int opt_level = ctx->opt_level;
    memset(ctx, 0, sizeof(*ctx));
    ctx->opt_level = opt_level;
    ctx->ir        = ir;
    ctx->arena     = arena;
    code_init(&ctx->code);
    ctx->rdata_cap = 1024;
    ctx->rdata     = (uint8_t *)xmalloc((size_t)ctx->rdata_cap);

    ctx->string_count = ir->str_count;
    ctx->strings = (X64String *)xmalloc((size_t)(ir->str_count + 1) *
                                        sizeof(X64String));
    for (int i = 0; i < ir->str_count; i++) {
        ctx->strings[i].data = ir->strings[i];
        ctx->strings[i].rdata_offset = rdata_add_string(ctx, ir->strings[i]);
    }

    Arena scratch;          /* used by one function after the other */
    arena_init(&scratch);
    for (int i = 0; i < ir->func_count; i++)
        gen_function(ctx, &ir->funcs[i], &scratch);
    if (ir->top_level.name != NULL)
        gen_function(ctx, &ir->top_level, &scratch);
    arena_free(&scratch);
    resolve_calls(ctx);
}

/* ═════════════════════════════════════════════════════════════
 * Debug dump
 * ═════════════════════════════════════════════════════════════ */

void x64_dump(const X64Ctx *ctx, FILE *out)
{
    fprintf(out, "=== x86-64 Code Generation Summary ===\n\n");

    fprintf(out, "Functions (%d):\n", ctx->func_count);
    for (int i = 0; i < ctx->func_count; i++) {
        const X64Func *f = &ctx->funcs[i];
        fprintf(out, "  [%d] %-20s offset=0x%04X size=%d stack=%d\n",
                i, f->name, f->text_offset, f->text_size, f->stack_size);
    }

    fprintf(out, "\nString literals (%d):\n", ctx->string_count);
    for (int i = 0; i < ctx->string_count; i++) {
        fprintf(out, "  [%d] rdata+0x%04X \"%s\"\n",
                i, ctx->strings[i].rdata_offset, ctx->strings[i].data);
    }

    fprintf(out, "\nUnresolved relocations (%d):\n", ctx->reloc_count);
    for (int i = 0; i < ctx->reloc_count; i++) {
        const Reloc *r = &ctx->relocs[i];
        const char *kind_s = "???";
        switch (r->kind) {
        case RELOC_REL32:     kind_s = "REL32";     break;
        case RELOC_ABS64:     kind_s = "ABS64";     break;
        case RELOC_RIP_REL32: kind_s = "RIP_REL32"; break;
        default: break;
        }
        fprintf(out, "  [%d] %s at .text+0x%04X â†’ %s (addend=%d)\n",
                i, kind_s, r->offset,
                r->target_sym ? r->target_sym : "(string)",
                r->addend);
    }

    fprintf(out, "\n.text raw (%d bytes):\n", ctx->code.len);
    for (int i = 0; i < ctx->code.len; i++) {
        if (i % 16 == 0) fprintf(out, "  %04X: ", i);
        fprintf(out, "%02X ", ctx->code.data[i]);
        if (i % 16 == 15 || i == ctx->code.len - 1) fprintf(out, "\n");
    }

    fprintf(out, "\n.rdata raw (%d bytes):\n", ctx->rdata_len);
    for (int i = 0; i < ctx->rdata_len; i++) {
        if (i % 16 == 0) fprintf(out, "  %04X: ", i);
        fprintf(out, "%02X ", ctx->rdata[i]);
        if (i % 16 == 15 || i == ctx->rdata_len - 1) fprintf(out, "\n");
    }
}
