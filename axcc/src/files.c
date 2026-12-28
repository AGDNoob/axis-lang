/*
 * files.c – Reading, finding and comparing files on Windows and Linux.
 */

/* Request POSIX.1-2008 so stat() and opendir() are complete. */
#ifndef _WIN32
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include "axis_files.h"
#include <ctype.h>
#include <errno.h>

#ifdef _WIN32
#  include <windows.h>
#  include <fcntl.h>
#  include <io.h>
#else
#  include <dirent.h>
#  include <sys/stat.h>
#endif

char *file_read(Arena *arena, FILE *f, size_t *len, const char **error)
{
    size_t cap = 64 * 1024, used = 0;
    char  *buf = xmalloc(cap);
    for (;;) {
        size_t n = fread(buf + used, 1, cap - used, f);
        used += n;
        if (n == 0 || used > AXIS_MAX_FILE_SIZE) break;
        if (used == cap) buf = xrealloc(buf, cap *= 2);
    }

    char *text = NULL;
    if (ferror(f))
        *error = strerror(errno);
    else if (used > AXIS_MAX_FILE_SIZE)
        *error = "the file is larger than 64 MB";
    else if (used >= 2 && (memcmp(buf, "\xFF\xFE", 2) == 0 ||
                           memcmp(buf, "\xFE\xFF", 2) == 0))
        *error = "the file is saved as UTF-16, only UTF-8 works";
    else {
        text = arena_strndup(arena, buf, used);
        *len = used;
    }
    free(buf);
    return text;
}

FILE *file_stdin(void)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    return stdin;
}

#ifdef _WIN32
static UINT g_console_code_page = 0;    /* the one from before */
#endif

void console_begin_utf8(void)
{
#ifdef _WIN32
    if (!_isatty(_fileno(stderr))) return;
    g_console_code_page = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);
    atexit(console_end_utf8);
#endif
}

void console_end_utf8(void)
{
#ifdef _WIN32
    if (g_console_code_page) SetConsoleOutputCP(g_console_code_page);
    g_console_code_page = 0;
#endif
}

bool file_replace(const char *old_path, const char *new_path)
{
#ifdef _WIN32
    return MoveFileExA(old_path, new_path, MOVEFILE_REPLACE_EXISTING);
#else
    return rename(old_path, new_path) == 0;
#endif
}

size_t path_folder_len(const char *path)
{
    size_t len = strlen(path);
#ifdef _WIN32
    while (len > 0 && !strchr("/\\:", path[len - 1])) len--;
#else
    while (len > 0 && path[len - 1] != '/') len--;
#endif
    return len;
}

bool file_id(const char *path, FileId *id)
{
#ifdef _WIN32
    HANDLE h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE |
                           FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info;
    bool ok = GetFileInformationByHandle(h, &info);
    CloseHandle(h);
    if (!ok) return false;
    id->device = info.dwVolumeSerialNumber;
    id->number = (uint64_t)info.nFileIndexHigh << 32 | info.nFileIndexLow;
#else
    struct stat st;
    if (stat(path, &st) != 0) return false;
    id->device = (uint64_t)st.st_dev;
    id->number = (uint64_t)st.st_ino;
#endif
    return true;
}

bool same_ignoring_case(const char *a, const char *b)
{
    while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b))
        a++, b++;
    return *a == *b;
}

NameMatch file_find(Arena *arena, const char *dir, char *name)
{
    NameMatch found = NAME_MISSING;
#ifdef _WIN32
    size_t len  = strlen(dir) + strlen(name) + 1;
    char  *path = arena_alloc(arena, len);
    snprintf(path, len, "%s%s", dir, name);

    /* Finds the file no matter how the name is written, and tells how the
     * name is written on the disk. */
    WIN32_FIND_DATAA data;
    HANDLE h = FindFirstFileA(path, &data);
    if (h == INVALID_HANDLE_VALUE) return NAME_MISSING;
    FindClose(h);
    if (strcmp(data.cFileName, name) == 0) return NAME_FOUND;
    if (same_ignoring_case(data.cFileName, name)) {
        memcpy(name, data.cFileName, strlen(name));
        found = NAME_OTHER_CASE;
    }
#else
    DIR *d = opendir(*dir ? dir : ".");
    if (!d) /* not allowed to list the folder: opening the file will tell */
        return errno == EACCES ? NAME_FOUND : NAME_MISSING;
    char *other = NULL;
    for (struct dirent *e; found != NAME_FOUND && (e = readdir(d)); ) {
        if (strcmp(e->d_name, name) == 0)
            found = NAME_FOUND;
        else if (!other && same_ignoring_case(e->d_name, name))
            other = arena_strdup(arena, e->d_name);
    }
    closedir(d);
    if (found == NAME_MISSING && other) {
        memcpy(name, other, strlen(name));
        found = NAME_OTHER_CASE;
    }
#endif
    return found;
}
