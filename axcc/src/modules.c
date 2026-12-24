/*
 * modules.c – Loads all files of a program and makes one program of them.
 *
 *   1. load_file():       read, tokenize and parse a file
 *   2. follow_imports():  find and load the files it imports
 *   3. bind_imports():    which names does a file get from other files?
 *   4. resolve_module():  replace all names in the AST by unique ones
 *   5. merge():           put all functions, fields and enums together
 */

#include "axis_modules.h"
#include "axis_lexer.h"
#include "axis_parser.h"
#include "axis_types.h"
#include "axis_error.h"
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>

/* A name that an import brings into a file */
struct Binding {
    const char *local;
    Module     *file;           /* import geometry.axis: the file */
    const char *target;         /* import Vec2 from ...: unique name */
    bool        is_enum;
    bool        is_used;
    SrcLoc      loc;
    Binding    *next;
};

/* ═════════════════════════════════════════════════════════════
 * Helpers
 * ═════════════════════════════════════════════════════════════ */

static void module_error(Modules *ms, const Module *m, SrcLoc loc,
                         const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    diag_reportv(DIAG_ERROR, m->file.path, m->file.text, loc.line, loc.col,
                 fmt, ap);
    va_end(ap);
    ms->failed = true;
    ms->error_count++;
    if (!ms->check_mode) exit(1);
    if (ms->error_count >= 20) {
        diag_simple(DIAG_ERROR, "too many errors, aborting");
        exit(1);
    }
}

/* Concatenate strings, the last argument is NULL */
static char *join(Arena *a, const char *first, ...)
{
    size_t  len = strlen(first);
    va_list ap;
    va_start(ap, first);
    for (const char *s; (s = va_arg(ap, const char *)); ) len += strlen(s);
    va_end(ap);

    char *out = arena_alloc(a, len + 1), *end = out + strlen(first);
    memcpy(out, first, strlen(first));
    va_start(ap, first);
    for (const char *s; (s = va_arg(ap, const char *)); end += strlen(s))
        memcpy(end, s, strlen(s));
    va_end(ap);
    return out;
}

/* The folder of a path with the separator at the end, "" if there is none */
static char *folder_of(Arena *a, const char *path)
{
    return arena_strndup(a, path, path_folder_len(path));
}

/* ═════════════════════════════════════════════════════════════
 * Loading files
 * ═════════════════════════════════════════════════════════════ */

static bool exports_something(const ASTProgram *ast)
{
    for (int i = 0; i < ast->func_count; i++)
        if (ast->functions[i].is_exported) return true;
    for (int i = 0; i < ast->field_count; i++)
        if (ast->field_defs[i].is_exported) return true;
    for (int i = 0; i < ast->enum_count; i++)
        if (ast->enum_defs[i].is_exported) return true;
    return false;
}

static bool has_function(const ASTProgram *ast, const char *name)
{
    for (int i = 0; i < ast->func_count; i++)
        if (strcmp(ast->functions[i].name, name) == 0) return true;
    return false;
}

/* Returns NULL if the file cannot be read, then *error says why. */
static Module *load_file(Modules *ms, const char *path, const char *name,
                         const char **error)
{
    if (ms->verbose) fprintf(stderr, "[axis] reading '%s'...\n", path);

    bool  from_stdin = ms->main_from_stdin && !ms->first;
    FILE *f = from_stdin ? file_stdin() : fopen(path, "rb");
    if (!f) {
        *error = strerror(errno);
        return NULL;
    }
    Module *m = ARENA_NEW(ms->arena, Module);
    m->file.path = path;
    m->file.text = file_read(ms->arena, f, &m->text_len, error);
    if (!from_stdin) fclose(f);
    if (!m->file.text) return NULL;
    m->name   = name;
    m->has_id = file_id(path, &m->id);

    Lexer lex;
    lexer_init(&lex, m->file.text, m->text_len, path, ms->arena);
    lex.check_mode = ms->check_mode;
    int    token_count = 0;
    Token *tokens = lexer_tokenize_all(&lex, &token_count);
    ms->error_count += lex.error_count;
    if (ms->dump_tokens) {
        fprintf(stderr, "file: %s\n", path);
        tokens_dump(tokens, token_count, stderr);
    }
    if (ms->verbose) fprintf(stderr, "[axis] %d tokens\n", token_count);

    Parser parser;
    parser_init(&parser, tokens, token_count, ms->arena, &m->file);
    parser.check_mode  = ms->check_mode;
    parser.is_imported = ms->first != NULL;
    m->ast = parser_parse(&parser);
    ms->error_count += parser.error_count;
    m->is_broken = lex.error_count + parser.error_count > 0;
    if (parser.error_count > 0) ms->failed = true;
    if (ms->dump_ast) ast_dump(m->ast, stderr);

    if (ms->last) ms->last->next = m;
    else          ms->first      = m;
    ms->last = m;
    return m;
}

static Module *find_loaded(Modules *ms, const FileId *id)
{
    for (Module *m = ms->first; m; m = m->next)
        if (m->has_id && m->id.device == id->device && m->id.number == id->number)
            return m;
    return NULL;
}

/* "shapes/../geometry" → "geometry" */
static char *shorten(Arena *a, const char *name)
{
    char  *out = arena_alloc(a, strlen(name) + 1);
    size_t len = 0;
    while (*name) {
        size_t part = strcspn(name, "/"), last = len;
        while (last > 0 && out[last - 1] != '/') last--;
        if (part == 2 && memcmp(name, "..", 2) == 0 && len > 0 &&
            strncmp(out + last, "..", 3) != 0)
        {
            len = last > 0 ? last - 1 : 0;
        } else {
            if (len > 0) out[len++] = '/';
            memcpy(out + len, name, part);
            len += part;
        }
        out[len] = '\0';
        name += part;
        if (*name == '/') name++;
    }
    return out;
}

/* The path on the disk for the name of a module.  It has the separators that
 * are used in the path of the main file. */
static char *path_of(Modules *ms, const char *name)
{
    const char *main_path = ms->first->file.path;
    char *folder = folder_of(ms->arena, main_path);
    char *path   = join(ms->arena, folder, name, ".axis", NULL);
#ifdef _WIN32
    if (!strchr(main_path, '/'))
        for (char *c = path + strlen(folder); *c; c++)
            if (*c == '/') *c = '\\';
#endif
    return path;
}

/* Go through the folders of an import one after the other.  Returns the file
 * as a path from the folder of the main file, or NULL after an error. */
static const char *find_import(Modules *ms, const Module *m,
                               const ASTImport *imp)
{
    Arena      *a      = ms->arena;
    char       *folder = folder_of(a, m->file.path);
    char       *actual = join(a, "", NULL);     /* with the right case */
    bool        other_case = false;
    const char *rest = imp->path;

    for (;;) {
        size_t part = strcspn(rest, "/");
        bool   last = rest[part] == '\0';
        char  *name = join(a, arena_strndup(a, rest, part),
                           last ? ".axis" : "", NULL);
        NameMatch found = strcmp(name, "..") == 0
                          ? NAME_FOUND : file_find(a, folder, name);
        if (found == NAME_MISSING) {
            module_error(ms, m, imp->loc, "cannot find '%s.axis' (imports are "
                         "relative to the folder of this file)", imp->path);
            return NULL;
        }
        if (found == NAME_OTHER_CASE) other_case = true;
        actual = join(a, actual, name, last ? "" : "/", NULL);
        if (last) break;
        folder = join(a, folder, name, "/", NULL);
        rest  += part + 1;
    }
    if (other_case && strcmp(actual + strlen(actual) - 5, ".axis") != 0) {
        module_error(ms, m, imp->loc, "cannot find '%s.axis', only '%s'. The "
                     "ending has to be in lower case", imp->path, actual);
        return NULL;
    }
    if (other_case) {
        module_error(ms, m, imp->loc, "cannot find '%s.axis', did you mean "
                     "'%s'? Upper and lower case have to match",
                     imp->path, actual);
        return NULL;
    }
    return join(a, folder_of(a, m->name), imp->path, NULL);
}

static Module *load_import(Modules *ms, const Module *m, const ASTImport *imp)
{
    if (imp->is_broken) {       /* the lexer has already said why */
        ms->failed = true;
        return NULL;
    }
    const char *name = find_import(ms, m, imp);
    if (!name) return NULL;

    /* Leave out the detours, unless they lead somewhere else (with symbolic
     * links they can). */
    const char *path  = path_of(ms, name);
    const char *nice  = shorten(ms->arena, name);
    FileId      id, nice_id;
    bool        exists = file_id(path, &id);
    if (exists && file_id(path_of(ms, nice), &nice_id) &&
        id.device == nice_id.device && id.number == nice_id.number)
    {
        name = nice;
        path = path_of(ms, nice);
    }

    Module     *found = exists ? find_loaded(ms, &id) : NULL;
    const char *error = NULL;
    if (!found) found = load_file(ms, path, name, &error);
    if (!found)
        module_error(ms, m, imp->loc, "cannot read '%s.axis': %s",
                     imp->path, error);
    else if (found == m) {
        module_error(ms, m, imp->loc, "a file cannot import itself");
        return NULL;
    } else if (found->ast->stmt_count > 0) {
        /* After a syntax error, the rest of a function can look like this */
        if (found->is_broken) ms->failed = true;
        else module_error(ms, m, imp->loc, "'%s.axis' cannot be imported, it "
                          "has code outside of functions (line %d)",
                          imp->path, found->ast->statements[0]->loc.line);
        return NULL;
    }
    return found;
}

static void follow_imports(Modules *ms, Module *m)
{
    int count  = m->ast->import_count;
    m->imports = arena_alloc(ms->arena, (size_t)count * sizeof(Module *));
    for (int i = 0; i < count; i++)
        m->imports[i] = load_import(ms, m, &m->ast->imports[i]);
}

/* ═════════════════════════════════════════════════════════════
 * Definitions and their unique names
 * ═════════════════════════════════════════════════════════════ */

typedef enum { DEF_FUNC = 1, DEF_TYPE = 2, DEF_ANY = 3 } DefKind;

typedef struct {
    DefKind kind;
    bool    is_enum;
    bool    is_exported;
    SrcLoc  loc;
} Def;

static bool find_def(const Module *m, const char *name, DefKind kinds, Def *def)
{
    const ASTProgram *ast = m->ast;
    if (kinds & DEF_FUNC)
        for (int i = 0; i < ast->func_count; i++)
            if (strcmp(ast->functions[i].name, name) == 0) {
                *def = (Def){ DEF_FUNC, false, ast->functions[i].is_exported,
                              ast->functions[i].loc };
                return true;
            }
    if (kinds & DEF_TYPE) {
        for (int i = 0; i < ast->field_count; i++)
            if (strcmp(ast->field_defs[i].name, name) == 0) {
                *def = (Def){ DEF_TYPE, false, ast->field_defs[i].is_exported,
                              ast->field_defs[i].loc };
                return true;
            }
        for (int i = 0; i < ast->enum_count; i++)
            if (strcmp(ast->enum_defs[i].name, name) == 0) {
                *def = (Def){ DEF_TYPE, true, ast->enum_defs[i].is_exported,
                              ast->enum_defs[i].loc };
                return true;
            }
    }
    return false;
}

/* The unique name of something that is defined in m */
static const char *unique_name(Modules *ms, const Module *m, const char *name,
                               DefKind kind)
{
    bool is_entry = m == ms->first && m->ast->mode == MODE_COMPILE &&
                    kind == DEF_FUNC && strcmp(name, "main") == 0 &&
                    has_function(m->ast, name);
    if (!m->file.prefix || is_entry) return name;
    return join(ms->arena, m->file.prefix, ".", name, NULL);
}

/* ═════════════════════════════════════════════════════════════
 * Imported names
 * ═════════════════════════════════════════════════════════════ */

static Binding *find_binding(const Module *m, const char *name)
{
    for (Binding *b = m->bindings; b; b = b->next)
        if (strcmp(b->local, name) == 0) return b;
    return NULL;
}

/* The name of an imported file, or NULL */
static Binding *find_file(const Module *m, const char *name)
{
    Binding *b = find_binding(m, name);
    return b && b->file ? b : NULL;
}

/* Find an exported name of another file for m.  Returns its unique name; if
 * the kind does not fit, the semantic pass will complain about it. */
static const char *find_export(Modules *ms, const Module *m, const Module *from,
                               const char *name, DefKind kind, SrcLoc loc,
                               Def *def)
{
    *def = (Def){ 0 };
    if (!find_def(from, name, kind, def) && !find_def(from, name, DEF_ANY, def)) {
        for (int i = 0; i < from->ast->import_count; i++) {
            const ASTImport *imp = &from->ast->imports[i];
            for (int n = 0; from->imports[i] && n < imp->name_count; n++)
                if (strcmp(imp->names[n].local, name) == 0) {
                    module_error(ms, m, loc, "'%s' is not defined in "
                                 "'%s.axis', import it from '%s.axis'", name,
                                 from->name, from->imports[i]->name);
                    return name;
                }
        }
        module_error(ms, m, loc, "there is no '%s' in '%s.axis'",
                     name, from->name);
    } else if (!def->is_exported) {
        module_error(ms, m, loc, "'%s' is private in '%s.axis', write "
                     "'export' in front of it to use it here",
                     name, from->name);
    }
    return unique_name(ms, from, name, def->kind);
}

static void add_binding(Modules *ms, Module *m, Binding binding)
{
    Def      own;
    Binding *other = find_binding(m, binding.local);
    if (other)
        module_error(ms, m, binding.loc, "'%s' is already imported in line %d",
                     binding.local, other->loc.line);
    else if (find_def(m, binding.local, DEF_ANY, &own))
        module_error(ms, m, binding.loc, "'%s' is already defined in line %d",
                     binding.local, own.loc.line);

    Binding **end = &m->bindings;
    while (*end) end = &(*end)->next;
    *end  = ARENA_NEW(ms->arena, Binding);
    **end = binding;
}

static void bind_imports(Modules *ms, Module *m)
{
    for (int i = 0; i < m->ast->import_count; i++) {
        const ASTImport *imp  = &m->ast->imports[i];
        Module          *from = m->imports[i];
        if (!from) continue;
        if (imp->local)
            add_binding(ms, m, (Binding){ .local = imp->local, .file = from,
                                          .loc = imp->loc });
        for (int n = 0; n < imp->name_count; n++) {
            const ASTImportName *in = &imp->names[n];
            Def         def;
            const char *target = find_export(ms, m, from, in->name, DEF_ANY,
                                             in->loc, &def);
            add_binding(ms, m, (Binding){ .local = in->local, .target = target,
                                          .is_enum = def.is_enum,
                                          .loc = in->loc });
        }
    }
}

/* ═════════════════════════════════════════════════════════════
 * What is exported has to be usable in other files
 * ═════════════════════════════════════════════════════════════ */

static void check_exported_type(Modules *ms, const Module *m, const char *owner,
                                const ASTTypeNode *t)
{
    if (!t) return;
    while (t->kind == TYPE_NODE_ARRAY) t = t->array.elem;
    Def def;
    if (!t->simple.file && find_def(m, t->simple.name, DEF_TYPE, &def) &&
        !def.is_exported)
        module_error(ms, m, t->loc, "'%s' is exported, but uses the private "
                     "type '%s'. Export '%s' too",
                     owner, t->simple.name, t->simple.name);
}

static void check_exported_members(Modules *ms, const Module *m,
                                   const char *owner,
                                   const ASTFieldMember *members, int count)
{
    for (int i = 0; i < count; i++) {
        if (members[i].inline_count > 0)
            check_exported_members(ms, m, owner, members[i].inline_members,
                                   members[i].inline_count);
        else
            check_exported_type(ms, m, owner, members[i].type_node);
    }
}

static void check_exports(Modules *ms, const Module *m)
{
    const ASTProgram *ast = m->ast;
    for (int i = 0; i < ast->func_count; i++) {
        const ASTFunction *fn = &ast->functions[i];
        Def type;
        if (find_def(m, fn->name, DEF_TYPE, &type) &&
            (fn->is_exported || type.is_exported))
            module_error(ms, m, fn->loc, "'%s' is the name of a function and "
                         "a type, so it cannot be exported", fn->name);
        if (!fn->is_exported) continue;
        for (int p = 0; p < fn->param_count; p++)
            check_exported_type(ms, m, fn->name, fn->params[p].type_node);
        check_exported_type(ms, m, fn->name, fn->return_type);
    }
    for (int i = 0; i < ast->field_count; i++)
        if (ast->field_defs[i].is_exported)
            check_exported_members(ms, m, ast->field_defs[i].name,
                                   ast->field_defs[i].members,
                                   ast->field_defs[i].member_count);
}

/* ═════════════════════════════════════════════════════════════
 * Resolving names: every use of a function or type gets the unique name
 * ═════════════════════════════════════════════════════════════ */

typedef struct Variable Variable;
struct Variable {
    const char *name;
    Variable   *next;
};

typedef struct {
    Modules  *ms;
    Module   *m;
    Variable *variables;        /* all that were declared so far */
} Resolver;

/* A name that is not defined in this file, but exported by one of the files
 * that it imports */
static bool forgot_file(Resolver *r, const char *name, DefKind kinds, SrcLoc loc)
{
    Def def;
    if (!r->m->bindings || find_def(r->m, name, kinds, &def)) return false;
    for (Binding *b = r->m->bindings; b; b = b->next)
        if (b->file && find_def(b->file, name, kinds, &def) && def.is_exported) {
            module_error(r->ms, r->m, loc, "'%s' is not defined here, write "
                         "'%s.%s' or import the name", name, b->local, name);
            return true;
        }
    return false;
}

/* A name without a file in front of it */
static const char *resolve_name(Resolver *r, const char *name, DefKind kind,
                                SrcLoc loc)
{
    Binding *b = find_binding(r->m, name);
    if (b && b->target) {
        b->is_used = true;
        return b->target;
    }
    /* Defined in this file, or the semantic pass will not find it.  A call
     * can also create a field. */
    forgot_file(r, name, kind == DEF_FUNC ? DEF_ANY : kind, loc);
    return unique_name(r->ms, r->m, name, kind);
}

/* geometry.axis.Vec2 instead of geometry.Vec2 */
static bool ending_in_code(Resolver *r, const Binding *b, const char *name,
                           SrcLoc loc)
{
    Def def;
    if (strcmp(name, "axis") != 0 || find_def(b->file, name, DEF_ANY, &def))
        return false;
    module_error(r->ms, r->m, loc, ENDING_IN_CODE, b->local);
    return true;
}

/* file.name */
static const char *resolve_in_file(Resolver *r, const char *file,
                                   const char *name, DefKind kind, SrcLoc loc)
{
    Binding *b = find_file(r->m, file);
    if (b) {
        b->is_used = true;
        Def def;
        if (ending_in_code(r, b, name, loc)) return name;
        return find_export(r->ms, r->m, b->file, name, kind, loc, &def);
    }
    for (int i = 0; i < r->m->ast->import_count; i++) {
        const ASTImport *imp  = &r->m->ast->imports[i];
        const char      *last = strrchr(imp->path, '/');
        last = last ? last + 1 : imp->path;
        if (imp->name_count > 0 && strcmp(last, file) == 0) {
            module_error(r->ms, r->m, loc, "'%s' is not an imported file, add "
                         "'import %s.axis' to use '%s.%s'",
                         file, imp->path, file, name);
            return name;
        }
    }
    module_error(r->ms, r->m, loc, "'%s' is not an imported file", file);
    return name;
}

static void resolve_type(Resolver *r, ASTTypeNode *t)
{
    if (!t) return;
    while (t->kind == TYPE_NODE_ARRAY) t = t->array.elem;
    if (t->simple.file)
        t->simple.name = resolve_in_file(r, t->simple.file, t->simple.name,
                                         DEF_TYPE, t->loc);
    else if (!type_is_builtin(t->simple.name) &&
             strcmp(t->simple.name, "void") != 0)
        t->simple.name = resolve_name(r, t->simple.name, DEF_TYPE, t->loc);
    t->simple.file = NULL;
}

/* Variables must not hide an imported file */
static void check_variable(Resolver *r, const char *name, SrcLoc loc)
{
    if (find_file(r->m, name))
        module_error(r->ms, r->m, loc,
                     "'%s' is already the name of an imported file", name);
    Variable *v = ARENA_NEW(r->ms->arena, Variable);
    v->name      = name;
    v->next      = r->variables;
    r->variables = v;
}

static bool is_variable(const Resolver *r, const char *name)
{
    for (const Variable *v = r->variables; v; v = v->next)
        if (strcmp(v->name, name) == 0) return true;
    return false;
}

static void check_value(Resolver *r, const char *name, SrcLoc loc)
{
    if (find_file(r->m, name))
        module_error(r->ms, r->m, loc, "'%s' is a file, not a value", name);
}

static void resolve_expr(Resolver *r, ASTExpr *e);

static void resolve_exprs(Resolver *r, ASTExpr **list, int count)
{
    for (int i = 0; i < count; i++) resolve_expr(r, list[i]);
}

/* object.member can also be Enum.Variant, file.Enum.Variant or a mistake */
static void resolve_field_access(Resolver *r, ASTExpr *e)
{
    ASTExpr *obj = e->field_access.object;

    if (obj->kind == EXPR_IDENT) {
        const char *name = obj->ident.name;
        Binding    *b    = find_binding(r->m, name);
        Def         def;
        if (b && b->file) {
            if (ending_in_code(r, b, e->field_access.member, e->loc)) return;
            int errors = r->ms->error_count;
            find_export(r->ms, r->m, b->file, e->field_access.member, DEF_ANY,
                        e->loc, &def);
            if (r->ms->error_count == errors)
                module_error(r->ms, r->m, e->loc, "'%s.%s' is not a value",
                             name, e->field_access.member);
        } else if (b ? b->is_enum
                     : find_def(r->m, name, DEF_TYPE, &def) && def.is_enum) {
            obj->ident.name = resolve_name(r, name, DEF_TYPE, e->loc);
        } else if (!b && !is_variable(r, name)) {
            forgot_file(r, name, DEF_TYPE, e->loc);
        }
        return;
    }

    if (obj->kind == EXPR_FIELD_ACCESS &&
        obj->field_access.object->kind == EXPR_IDENT &&
        find_file(r->m, obj->field_access.object->ident.name))
    {
        const char *variant = e->field_access.member;
        const char *name    = resolve_in_file(
            r, obj->field_access.object->ident.name, obj->field_access.member,
            DEF_TYPE, e->loc);
        e->kind = EXPR_ENUM_ACCESS;
        e->enum_access.enum_name = name;
        e->enum_access.variant   = variant;
        e->enum_access.file      = NULL;
        return;
    }

    resolve_expr(r, obj);
}

static void resolve_expr(Resolver *r, ASTExpr *e)
{
    if (!e) return;
    switch (e->kind) {
    case EXPR_INT_LIT:
    case EXPR_STRING_LIT:
    case EXPR_BOOL_LIT:
    case EXPR_INPUT_FAILED:
        break;
    case EXPR_IDENT:
        check_value(r, e->ident.name, e->loc);
        break;
    case EXPR_BINARY:
        resolve_expr(r, e->binary.left);
        resolve_expr(r, e->binary.right);
        break;
    case EXPR_UNARY:
        resolve_expr(r, e->unary.operand);
        break;
    case EXPR_CALL:
        e->call.name = e->call.file
            ? resolve_in_file(r, e->call.file, e->call.name, DEF_FUNC, e->loc)
            : resolve_name(r, e->call.name, DEF_FUNC, e->loc);
        e->call.file = NULL;
        resolve_exprs(r, e->call.args, e->call.arg_count);
        break;
    case EXPR_INDEX:
        resolve_expr(r, e->index.array);
        resolve_expr(r, e->index.index);
        break;
    case EXPR_FIELD_ACCESS:
        resolve_field_access(r, e);
        break;
    case EXPR_ENUM_ACCESS:
        e->enum_access.enum_name = e->enum_access.file
            ? resolve_in_file(r, e->enum_access.file, e->enum_access.enum_name,
                              DEF_TYPE, e->loc)
            : resolve_name(r, e->enum_access.enum_name, DEF_TYPE, e->loc);
        e->enum_access.file = NULL;
        break;
    case EXPR_ARRAY_LIT:
        resolve_exprs(r, e->array_lit.elements, e->array_lit.count);
        break;
    case EXPR_COPY:
        resolve_expr(r, e->copy.expr);
        break;
    case EXPR_COPY_CAST:
        resolve_expr(r, e->copy_cast.expr);
        resolve_type(r, e->copy_cast.target_type);
        break;
    case EXPR_RANGE:
        resolve_expr(r, e->range.start);
        resolve_expr(r, e->range.end);
        resolve_expr(r, e->range.step);
        break;
    case EXPR_INPUT:
        resolve_expr(r, e->input.prompt);
        break;
    }
}

static void resolve_stmt(Resolver *r, ASTStmt *st);

static void resolve_block(Resolver *r, ASTStmt **stmts, int count)
{
    for (int i = 0; i < count; i++) resolve_stmt(r, stmts[i]);
}

static void resolve_stmt(Resolver *r, ASTStmt *st)
{
    switch (st->kind) {
    case STMT_VAR_DECL:
        check_variable(r, st->var_decl.name, st->loc);
        resolve_type(r, st->var_decl.type_node);
        resolve_expr(r, st->var_decl.value);
        break;
    case STMT_ASSIGN:
        check_value(r, st->assign.name, st->loc);
        resolve_expr(r, st->assign.value);
        break;
    case STMT_INDEX_ASSIGN:
        resolve_expr(r, st->index_assign.array);
        resolve_expr(r, st->index_assign.index);
        resolve_expr(r, st->index_assign.value);
        break;
    case STMT_FIELD_ASSIGN:
        resolve_expr(r, st->field_assign.object);
        resolve_expr(r, st->field_assign.value);
        break;
    case STMT_COMPOUND_ASSIGN:
        resolve_expr(r, st->compound_assign.target);
        resolve_expr(r, st->compound_assign.value);
        break;
    case STMT_EXPR:
        resolve_expr(r, st->expr_stmt.expr);
        break;
    case STMT_WRITE:
        resolve_expr(r, st->write.value);
        break;
    case STMT_IF:
        resolve_expr(r, st->if_stmt.condition);
        resolve_block(r, st->if_stmt.body, st->if_stmt.body_count);
        resolve_block(r, st->if_stmt.else_body, st->if_stmt.else_count);
        break;
    case STMT_WHILE:
        resolve_expr(r, st->while_loop.condition);
        resolve_block(r, st->while_loop.body, st->while_loop.body_count);
        break;
    case STMT_REPEAT:
        resolve_block(r, st->repeat_loop.body, st->repeat_loop.body_count);
        break;
    case STMT_FOR:
        check_variable(r, st->for_loop.var_name, st->loc);
        resolve_expr(r, st->for_loop.iterable);
        resolve_block(r, st->for_loop.body, st->for_loop.body_count);
        break;
    case STMT_RETURN:
        resolve_expr(r, st->return_stmt.value);
        break;
    case STMT_MATCH:
        resolve_expr(r, st->match.expr);
        for (int i = 0; i < st->match.arm_count; i++) {
            resolve_expr(r, st->match.arms[i].pattern);
            resolve_block(r, st->match.arms[i].body,
                          st->match.arms[i].body_count);
        }
        break;
    case STMT_SYSCALL:
        resolve_exprs(r, st->syscall.args, st->syscall.arg_count);
        break;
    case STMT_UPDATE_CAST:
        resolve_type(r, st->update_cast.target_type);
        break;
    case STMT_BREAK:
    case STMT_CONTINUE:
        break;
    }
}

static void resolve_members(Resolver *r, ASTFieldMember *members, int count)
{
    for (int i = 0; i < count; i++) {
        ASTFieldMember *m = &members[i];
        if (m->inline_count > 0)
            resolve_members(r, m->inline_members, m->inline_count);
        else
            resolve_type(r, m->type_node);
        resolve_expr(r, m->default_value);
    }
}

static void resolve_module(Modules *ms, Module *m)
{
    Resolver    r   = { ms, m, NULL };
    ASTProgram *ast = m->ast;
    for (int i = 0; i < ast->field_count; i++)
        resolve_members(&r, ast->field_defs[i].members,
                        ast->field_defs[i].member_count);
    for (int i = 0; i < ast->func_count; i++) {
        ASTFunction *fn = &ast->functions[i];
        for (int p = 0; p < fn->param_count; p++) {
            check_variable(&r, fn->params[p].name, fn->params[p].loc);
            resolve_type(&r, fn->params[p].type_node);
        }
        resolve_type(&r, fn->return_type);
        resolve_block(&r, fn->body, fn->body_count);
    }
    resolve_block(&r, ast->statements, ast->stmt_count);
}

static void warn_unused_imports(const Module *m)
{
    for (const Binding *b = m->bindings; b; b = b->next)
        if (!b->is_used)
            diag_report(DIAG_WARNING, m->file.path, m->file.text, b->loc.line,
                        b->loc.col, "unused import '%s'", b->local);
}

/* ═════════════════════════════════════════════════════════════
 * One program
 * ═════════════════════════════════════════════════════════════ */

static ASTProgram *merge(Modules *ms)
{
    int funcs = 0, fields = 0, enums = 0;
    for (Module *m = ms->first; m; m = m->next) {
        funcs  += m->ast->func_count;
        fields += m->ast->field_count;
        enums  += m->ast->enum_count;
    }

    ASTProgram *prog = ARENA_NEW(ms->arena, ASTProgram);
    *prog = *ms->first->ast;
    prog->functions  = arena_alloc(ms->arena, (size_t)funcs  * sizeof(ASTFunction));
    prog->field_defs = arena_alloc(ms->arena, (size_t)fields * sizeof(ASTFieldDef));
    prog->enum_defs  = arena_alloc(ms->arena, (size_t)enums  * sizeof(ASTEnumDef));
    prog->func_count = prog->field_count = prog->enum_count = 0;

    for (Module *m = ms->first; m; m = m->next) {
        for (int i = 0; i < m->ast->func_count; i++) {
            ASTFunction *fn = &prog->functions[prog->func_count++];
            *fn = m->ast->functions[i];
            fn->name = unique_name(ms, m, fn->name, DEF_FUNC);
        }
        for (int i = 0; i < m->ast->field_count; i++) {
            ASTFieldDef *fd = &prog->field_defs[prog->field_count++];
            *fd = m->ast->field_defs[i];
            fd->name = unique_name(ms, m, fd->name, DEF_TYPE);
        }
        for (int i = 0; i < m->ast->enum_count; i++) {
            ASTEnumDef *ed = &prog->enum_defs[prog->enum_count++];
            *ed = m->ast->enum_defs[i];
            ed->name = unique_name(ms, m, ed->name, DEF_TYPE);
        }
    }
    return prog;
}

/* The name of the main file without folders and ".axis".  It can contain
 * characters that no import can have, they are replaced by '-'.  Without
 * ".axis" it gets one at the end, so that it differs from all imports. */
static const char *main_name(Arena *a, const char *path)
{
    char  *name = arena_strdup(a, path + strlen(folder_of(a, path)));
    size_t len  = strlen(name);
    if (len > 5 && strcmp(name + len - 5, ".axis") == 0) name[len - 5] = '\0';
    else name = join(a, name, "-", NULL);
    for (char *c = name; *c; c++)
        if (!isalnum((unsigned char)*c) && *c != '_') *c = '-';
    return name;
}

void modules_init(Modules *ms, Arena *arena)
{
    memset(ms, 0, sizeof(*ms));
    ms->arena = arena;
}

ASTProgram *modules_load(Modules *ms, const char *path)
{
    const char *error = NULL;
    Module *main_file = load_file(ms, path, main_name(ms->arena, path), &error);
    if (!main_file) {
        fprintf(stderr, "error: cannot open '%s': %s\n", path, error);
        ms->error_count++;
        return NULL;
    }

    /* Files that are only there to be imported can be checked on their own */
    ASTProgram *ast = main_file->ast;
    if (!ms->failed && ast->mode == MODE_COMPILE && !has_function(ast, "main") &&
        !(ms->check_mode && exports_something(ast)))
        module_error(ms, main_file, ast->end_loc,
                     "compile mode requires a 'func main()' definition");

    /* The list grows while files are loaded */
    for (Module *m = ms->first; m; m = m->next) follow_imports(ms, m);

    if (ms->first->next)
        for (Module *m = ms->first; m; m = m->next) m->file.prefix = m->name;

    if (ms->failed) return NULL;
    for (Module *m = ms->first; m; m = m->next) check_exports(ms, m);
    for (Module *m = ms->first; m; m = m->next) bind_imports(ms, m);
    for (Module *m = ms->first; m; m = m->next) resolve_module(ms, m);
    if (ms->failed) return NULL;
    if (ms->check_unused)
        for (Module *m = ms->first; m; m = m->next) warn_unused_imports(m);
    return merge(ms);
}
