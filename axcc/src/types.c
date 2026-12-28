/*
 * types.c – Type layout shared by the semantic pass and the IR generator.
 */

#include "axis_types.h"
#include <string.h>

static const struct {
    const char *name;
    int         size;
    bool        is_integer;
    bool        is_unsigned;
} builtin_types[] = {
    {"i8",   1, true,  false}, {"i16", 2, true,  false},
    {"i32",  4, true,  false}, {"i64", 8, true,  false},
    {"u8",   1, true,  true }, {"u16", 2, true,  true },
    {"u32",  4, true,  true }, {"u64", 8, true,  true },
    {"bool", 1, false, true }, {"str", 8, false, true },
};

static int builtin_index(const char *name)
{
    if (!name) return -1;
    for (size_t i = 0; i < AXIS_ARRAY_LEN(builtin_types); i++)
        if (strcmp(builtin_types[i].name, name) == 0) return (int)i;
    return -1;
}

ASTFieldDef *type_find_field(const TypeEnv *env, const char *name)
{
    if (!name) return NULL;
    for (int i = 0; i < env->field_count; i++)
        if (strcmp(env->fields[i].name, name) == 0) return &env->fields[i];
    return NULL;
}

ASTEnumDef *type_find_enum(const TypeEnv *env, const char *name)
{
    if (!name) return NULL;
    for (int i = 0; i < env->enum_count; i++)
        if (strcmp(env->enums[i].name, name) == 0) return &env->enums[i];
    return NULL;
}

ASTFieldMember *type_find_member(const ASTFieldDef *fd, const char *name)
{
    for (int i = 0; i < fd->member_count; i++)
        if (strcmp(fd->members[i].name, name) == 0) return &fd->members[i];
    return NULL;
}

const char *type_resolve(const TypeEnv *env, const char *name)
{
    ASTEnumDef *ed = type_find_enum(env, name);
    return ed ? ed->underlying_type : name;
}

bool type_is_integer(const char *name)
{
    int i = builtin_index(name);
    return i >= 0 && builtin_types[i].is_integer;
}

bool type_is_builtin(const char *name)
{
    return builtin_index(name) >= 0;
}

bool type_is_unsigned(const TypeEnv *env, const char *name)
{
    int i = builtin_index(type_resolve(env, name));
    return i >= 0 && builtin_types[i].is_unsigned;
}

/* Keep a size small enough that adding some of them fits into an int */
static int limit_size(int64_t size)
{
    return (int)AXIS_MIN(size, 2 * STACK_RESERVE);
}

int type_size_of(const TypeEnv *env, const char *name)
{
    ASTFieldDef *fd = type_find_field(env, name);
    if (fd) {
        int total = 0;
        for (int i = 0; i < fd->member_count; i++)
            total = limit_size((int64_t)total +
                               type_node_size(env, fd->members[i].type_node));
        return total;
    }
    int i = builtin_index(type_resolve(env, name));
    return i >= 0 ? builtin_types[i].size : 8;
}

int type_node_size(const TypeEnv *env, const ASTTypeNode *node)
{
    if (!node) return 8;
    if (node->kind == TYPE_NODE_ARRAY)
        return limit_size((int64_t)type_node_size(env, node->array.elem) *
                          (node->array.size > 0 ? node->array.size : 1));
    return type_size_of(env, node->simple.name);
}

int type_member_offset(const TypeEnv *env, const ASTFieldDef *fd,
                       const ASTFieldMember *member)
{
    int off = 0;
    for (int i = 0; i < fd->member_count && &fd->members[i] != member; i++)
        off += type_node_size(env, fd->members[i].type_node);
    return off;
}

const char *type_node_name(const ASTTypeNode *node)
{
    if (!node) return "void";
    return node->kind == TYPE_NODE_ARRAY ? "array" : node->simple.name;
}

int type_param_slot_size(const TypeEnv *env, const ASTTypeNode *node)
{
    int size = type_node_size(env, node);
    return size < 8 ? 8 : size;
}
