/*
 * axis_regalloc.h – Register allocation.
 *
 * Decides for every temp of a function whether it lives in a register or on
 * the stack.  The code generator describes first, instruction by instruction,
 * what the IR alone does not tell (InstrInfo).
 */
#ifndef AXIS_REGALLOC_H
#define AXIS_REGALLOC_H

#include "axis_ir.h"
#include "axis_asm.h"

#define REG_BIT(r)   (1u << (r))

/* Registers that a call may change, and those that it leaves alone */
#define CALLER_SAVED (REG_BIT(RAX) | REG_BIT(RCX) | REG_BIT(RDX) | \
                      REG_BIT(R8)  | REG_BIT(R9)  | REG_BIT(R10) | REG_BIT(R11))
#define CALLEE_SAVED (0xFFFFu & ~(CALLER_SAVED | REG_BIT(RSP)))

enum {                      /* InstrInfo.drop */
    DROP_DEST = 1, DROP_SRC1 = 2, DROP_SRC2 = 4
};

typedef struct {
    int      at;            /* the instruction that reads the operands: this one
                             * or a later one that includes it; -1 = removed */
    int      part;          /* the instruction that this one includes, or -1 */
    int      next_part;     /* used by the allocator */
    uint8_t  drop;          /* operands that do not need a place (DROP_...) */
    bool     keep_flags;    /* the CPU flags are still needed afterwards */
    bool     late;          /* this part reads its operands when the register of
                             * the result may be overwritten already */
    uint16_t clobber;       /* registers overwritten after reading operands */
    uint16_t reserve;       /* registers needed for intermediate results */
} InstrInfo;

/* A temp that the function receives in a register or from its caller's stack */
typedef struct {
    int  temp;
    int  index;             /* number of the parameter */
    int  size;
    bool is_unsigned;
} EntryTemp;

typedef struct LiveClass LiveClass;
typedef struct BusyList  BusyList;

typedef struct {
    const IRFunc    *fn;
    InstrInfo       *info;
    const EntryTemp *entry;
    int              entry_count;
    Arena           *arena;

    /* Result */
    int             *reg;           /* temp -> register, or NO_REG */
    int             *slot;          /* temp -> stack slot, or -1 */
    bool            *wide;          /* temp -> does it need 64 bits? */
    int              slot_count;
    uint32_t         used;          /* registers with a temp in them */

    /* Internal */
    int             *class_of;      /* temps joined by a move share a class */
    LiveClass       *classes;
    BusyList        *busy;          /* per register, sorted by position */
} RegAlloc;

/* Find out where every temp is live and which temps can share a register */
void regalloc_prepare(RegAlloc *ra, const IRFunc *fn, InstrInfo *info,
                      const EntryTemp *entry, int entry_count, Arena *arena);

/* Assign registers; may be repeated after changing InstrInfo.reserve */
void regalloc_assign(RegAlloc *ra);

/* Is no temp in the register while instruction i reads its operands and, with
 * 'whole', until it has written its result? */
bool regalloc_is_free(const RegAlloc *ra, int reg, int i, bool whole);

void regalloc_free(RegAlloc *ra);

#endif /* AXIS_REGALLOC_H */
