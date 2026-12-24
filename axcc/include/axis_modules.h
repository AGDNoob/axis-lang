/*
 * axis_modules.h – Programs that consist of several files.
 *
 * Loads the main file and everything it imports, resolves the names and
 * merges all files into one ASTProgram.  The passes after this one do not
 * know that there was more than one file: every function, field and enum has
 * a unique name with its file in front, for example "geometry.Vec2".
 * A program with a single file keeps its plain names.
 */
#ifndef AXIS_MODULES_H
#define AXIS_MODULES_H

#include "axis_ast.h"
#include "axis_arena.h"
#include "axis_files.h"

typedef struct Module  Module;
typedef struct Binding Binding;

/* One file of the program */
struct Module {
    SourceFile  file;
    size_t      text_len;
    const char *name;           /* path from the folder of the main file
                                 * without ".axis": "shapes/circle"         */
    bool        is_broken;      /* has syntax errors                        */
    bool        has_id;
    FileId      id;
    ASTProgram *ast;
    Module    **imports;        /* for every ast->imports, NULL if missing  */
    Binding    *bindings;       /* names that come from other files         */
    Module     *next;
};

typedef struct {
    Arena  *arena;
    bool    check_mode;         /* report all errors, not only the first */
    bool    check_unused;       /* report unused imports */
    bool    main_from_stdin;    /* read the text of the main file from there */
    bool    dump_tokens;
    bool    dump_ast;
    bool    verbose;

    Module *first, *last;       /* all files, the main file is the first one */
    int     error_count;
    bool    failed;             /* the program cannot be analysed further */
} Modules;

void        modules_init(Modules *ms, Arena *arena);

/* Returns the whole program, or NULL after an error (printed to stderr). */
ASTProgram *modules_load(Modules *ms, const char *path);

#endif /* AXIS_MODULES_H */
