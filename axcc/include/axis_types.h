/*
 * axis_types.h – Type layout shared by the semantic pass and the IR generator.
 *
 * Sizes, signedness and member offsets have to agree between the pass that
 * reserves stack space and the pass that emits the accesses, so both ask here.
 */
#ifndef AXIS_TYPES_H
#define AXIS_TYPES_H

#include "axis_common.h"
#include "axis_ast.h"

/* User-defined types that are in scope for a program */
typedef struct {
    ASTFieldDef *fields;
    int          field_count;
    ASTEnumDef  *enums;
    int          enum_count;
} TypeEnv;

ASTFieldDef    *type_find_field(const TypeEnv *env, const char *name);
ASTEnumDef     *type_find_enum(const TypeEnv *env, const char *name);
ASTFieldMember *type_find_member(const ASTFieldDef *fd, const char *name);

/* Enum names resolve to their underlying integer type, others to themselves */
const char *type_resolve(const TypeEnv *env, const char *name);

bool type_is_integer(const char *name);      /* i8..i64, u8..u64 (no enums) */
bool type_is_builtin(const char *name);      /* integers, bool, str         */

/* true for u8..u64, bool and enums with an unsigned underlying type */
bool type_is_unsigned(const TypeEnv *env, const char *name);

/* A bit of the stack is needed for other things */
#define MAX_VARIABLES (STACK_RESERVE - 0x10000)

/* Size in bytes of a scalar, enum or field type.  Types that are too large for
 * any program can have a smaller size here, but one above MAX_VARIABLES. */
int  type_size_of(const TypeEnv *env, const char *name);

/* Size in bytes of any type node, including arrays */
int  type_node_size(const TypeEnv *env, const ASTTypeNode *node);

/* Byte offset of a member inside its field type */
int  type_member_offset(const TypeEnv *env, const ASTFieldDef *fd,
                        const ASTFieldMember *member);

/* Name of a type node: the simple name, "array" or "void" (NULL node) */
const char *type_node_name(const ASTTypeNode *node);

/* Stack space for a by-value aggregate parameter.  The prologue parks the
 * 8-byte source pointer in the slot first, so it is never smaller than that. */
int  type_param_slot_size(const TypeEnv *env, const ASTTypeNode *node);

#endif /* AXIS_TYPES_H */
