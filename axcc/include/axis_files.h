/*
 * axis_files.h – What the compiler needs to know about files on disk.
 *
 * The only place with system calls for this.  It is separate from the rest
 * of the front end, because windows.h has a TokenType of its own.
 */
#ifndef AXIS_FILES_H
#define AXIS_FILES_H

#include "axis_common.h"
#include "axis_arena.h"

#define AXIS_MAX_FILE_SIZE (64 * 1024 * 1024)

/* Read everything up to the end.  Returns arena-allocated, 0-terminated text
 * or NULL, then *error says why. */
char *file_read(Arena *arena, FILE *f, size_t *len, const char **error);

/* Standard input without any conversion of line breaks */
FILE  *file_stdin(void);

/* Let a Windows console show UTF-8 until the program ends or calls the other
 * function, which it does before it starts a script. */
void console_begin_utf8(void);
void console_end_utf8(void);

/* Rename a file, and replace the one that has the new name already.  Fails on
 * Windows if that one is a running program. */
bool file_replace(const char *old_path, const char *new_path);

/* Length of the folder in front of the file name, with the separator */
size_t path_folder_len(const char *path);

/* Two paths lead to the same file if they have the same FileId. */
typedef struct { uint64_t device, number; } FileId;

bool file_id(const char *path, FileId *id);     /* false if there is no file */

typedef enum {
    NAME_MISSING,
    NAME_OTHER_CASE,        /* only differs in upper and lower case */
    NAME_FOUND,
} NameMatch;

bool same_ignoring_case(const char *a, const char *b);

/* Look for a file or folder in dir ("" or with a separator at the end).
 * With NAME_OTHER_CASE, name is changed to the one that exists. */
NameMatch file_find(Arena *arena, const char *dir, char *name);

#endif /* AXIS_FILES_H */
