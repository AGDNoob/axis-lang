/*
 * main.c – AXIS language driver
 *
 * Usage:
 *   axis run   <file.axis>                 Run a script-mode file
 *   axis build <file.axis> [-o <output>]   Compile a compile-mode file
 *   axis <file.axis>                       Auto-detect mode
 *
 * Pipeline:  source files → Lexer → Parser → Modules → Semantic → IR →
 *            x86-64 → PE → .exe
 */

#include "axis_common.h"
#include "axis_arena.h"
#include "axis_ast.h"
#include "axis_modules.h"
#include "axis_semantic.h"
#include "axis_error.h"
#include "axis_ir.h"
#include "axis_x64.h"
#include "axis_pe.h"
#include "axis_elf.h"
#include "axis_opt.h"
#include "axis_ssa.h"

#include <errno.h>
#include <sys/stat.h>

#ifdef _WIN32
    #include <direct.h>
    #include <process.h>
    #define axis_mkdir(p) _mkdir(p)
    #define axis_getpid() _getpid()
    #define PATH_SEP '\\'
#else
    #include <sys/wait.h>
    #include <unistd.h>
    #define axis_mkdir(p) mkdir(p, 0755)
    #define axis_getpid() getpid()
    #define PATH_SEP '/'
#endif

/* ═════════════════════════════════════════════════════════════
 * Command modes
 * ═════════════════════════════════════════════════════════════ */

typedef enum {
    CMD_NONE,       /* auto-detect */
    CMD_RUN,        /* axis run file.axis   */
    CMD_BUILD,      /* axis build file.axis */
    CMD_CHECK,      /* axis check file.axis */
    CMD_HELP,
    CMD_VERSION,
} CmdMode;

typedef enum {
    FMT_DEFAULT,    /* use current OS format */
    FMT_PE,         /* Windows PE */
    FMT_ELF,        /* Linux ELF64 */
} OutputFormat;

/* ═════════════════════════════════════════════════════════════
 * Command-line options
 * ═════════════════════════════════════════════════════════════ */

typedef struct {
    CmdMode      command;
    const char  *input_file;
    const char  *output_file;   /* only for build */
    OutputFormat format;
    OptLevel     opt_level;     /* -O0, -O1, -O2 (default), -O3, -Os */
    bool         dump_tokens;
    bool         dump_ast;
    bool         dump_ir;
    bool         dump_x64;
    bool         verbose;
    /* check mode flags */
    bool         check_dead;
    bool         check_unused;
    bool         check_all;
    bool         check_stdin;
} Options;

/* ═════════════════════════════════════════════════════════════
 * Usage / Help
 * ═════════════════════════════════════════════════════════════ */

static void print_usage(const char *prog) {
    fprintf(stderr,
        "AXIS Language %s\n"
        "\n"
        "Usage:\n"
        "  %s <file.axis>                   Auto-detect mode and run/compile\n"
        "  %s run <file.axis>               Run a script (mode script)\n"
        "  %s build <file.axis> [-o out]    Compile to binary (mode compile)\n"
        "  %s check <file.axis> [flags]     Check source for errors\n"
        "\n"
        "Options:\n"
        "  -o <file>       Output file (build mode)\n"
        "  --pe            Output Windows PE executable\n"
        "  --elf           Output Linux ELF64 executable\n"
        "  --dump-tokens   Print token stream\n"
        "  --dump-ast      Print AST\n"
        "  --dump-ir       Print IR\n"
        "  --dump-x64      Print x64 code info\n"
        "  -O0             No optimization (debug-friendly)\n"
        "  -O1             Optimize, but keep the program small\n"
        "  -O2             Optimize for speed (default)\n"
        "  -O3             Faster loops over arrays and more inlining, larger programs\n"
        "  -Os             Optimize for size\n"
        "  -v, --verbose   Verbose output\n"
        "  -V, --version   Show version\n"
        "  -h, --help      Show this help\n"
        "\n"
        "Check flags:\n"
        "  --unused        Warn about unused variables and imports\n"
        "  --dead          Warn about dead code\n"
        "  --all           Enable all check warnings\n"
        "  --stdin         Read the text of the file from standard input\n"
        "\n"
        "Examples:\n"
        "  %s hello.axis                    # auto-detect and run/compile\n"
        "  %s run script.axis               # run script mode file\n"
        "  %s build prog.axis -o prog.exe   # compile to binary\n"
        "  %s check prog.axis --all         # check for all issues\n",
        AXIS_VERSION_STR, prog, prog, prog, prog, prog, prog, prog, prog);
}

static void print_version(void) {
    printf("axis %s\n", AXIS_VERSION_STR);
}

/* ═════════════════════════════════════════════════════════════
 * Argument parsing
 * ═════════════════════════════════════════════════════════════ */

static int parse_args(int argc, char **argv, Options *opts) {
    memset(opts, 0, sizeof(*opts));
    opts->command = CMD_NONE;
    opts->opt_level = OPT_O2;  /* default optimization level */

    if (argc < 2) {
        opts->command = CMD_HELP;
        return 0;
    }

    /* Check first arg for a command word */
    const char *first = argv[1];
    int arg_start = 1;

    if (strcmp(first, "-h") == 0 || strcmp(first, "--help") == 0
        || strcmp(first, "help") == 0) {
        opts->command = CMD_HELP;
        return 0;
    }
    if (strcmp(first, "--version") == 0 || strcmp(first, "-V") == 0) {
        opts->command = CMD_VERSION;
        return 0;
    }
    if (strcmp(first, "run") == 0) {
        opts->command = CMD_RUN;
        arg_start = 2;
    } else if (strcmp(first, "build") == 0) {
        opts->command = CMD_BUILD;
        arg_start = 2;
    } else if (strcmp(first, "check") == 0) {
        opts->command = CMD_CHECK;
        arg_start = 2;
    }

    /* Parse remaining arguments */
    for (int i = arg_start; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            opts->command = CMD_HELP;
            return 0;
        }
        if (strcmp(arg, "--version") == 0) {
            opts->command = CMD_VERSION;
            return 0;
        }
        if (strcmp(arg, "-o") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: -o requires an argument\n");
                return 1;
            }
            opts->output_file = argv[++i];
            continue;
        }
        if (strcmp(arg, "--pe") == 0)          { opts->format = FMT_PE; continue; }
        if (strcmp(arg, "--elf") == 0)         { opts->format = FMT_ELF; continue; }
        if (strcmp(arg, "--unused") == 0)      { opts->check_unused = true; continue; }
        if (strcmp(arg, "--dead") == 0)        { opts->check_dead = true; continue; }
        if (strcmp(arg, "--all") == 0)         { opts->check_all = true; continue; }
        if (strcmp(arg, "--stdin") == 0)       { opts->check_stdin = true; continue; }
        if (strcmp(arg, "--dump-tokens") == 0) { opts->dump_tokens = true; continue; }
        if (strcmp(arg, "--dump-ast") == 0)    { opts->dump_ast = true; continue; }
        if (strcmp(arg, "--dump-ir") == 0)     { opts->dump_ir = true; continue; }
        if (strcmp(arg, "--dump-x64") == 0)    { opts->dump_x64 = true; continue; }
        if (strcmp(arg, "-v") == 0 || strcmp(arg, "--verbose") == 0) {
            opts->verbose = true;
            continue;
        }
        if (strcmp(arg, "-O0") == 0) { opts->opt_level = OPT_O0; continue; }
        if (strcmp(arg, "-O1") == 0) { opts->opt_level = OPT_O1; continue; }
        if (strcmp(arg, "-O2") == 0) { opts->opt_level = OPT_O2; continue; }
        if (strcmp(arg, "-O3") == 0) { opts->opt_level = OPT_O3; continue; }
        if (strcmp(arg, "-Os") == 0) { opts->opt_level = OPT_Os; continue; }
        /* Unknown flag */
        if (arg[0] == '-') {
            fprintf(stderr, "error: unknown option '%s'\n", arg);
            return 1;
        }
        /* Positional: input file */
        if (opts->input_file) {
            fprintf(stderr, "error: multiple input files not supported\n");
            return 1;
        }
        opts->input_file = arg;
    }

    if (opts->command != CMD_HELP && opts->command != CMD_VERSION
        && !opts->input_file) {
        fprintf(stderr, "error: no input file\n");
        return 1;
    }
    if (opts->check_stdin && opts->command != CMD_CHECK) {
        fprintf(stderr, "error: --stdin only works with 'axis check'\n");
        return 1;
    }

    return 0;
}

/* ═════════════════════════════════════════════════════════════
 * Ensure __axcache__ directory exists
 * ═════════════════════════════════════════════════════════════ */

static void ensure_cache_dir(const char *input_path) {
    /* Put __axcache__ next to the input file */
    char dir[1024];
    const char *last_sep = strrchr(input_path, PATH_SEP);
#ifdef _WIN32
    /* Also check forward slash on Windows */
    const char *last_fwd = strrchr(input_path, '/');
    if (last_fwd && (!last_sep || last_fwd > last_sep)) last_sep = last_fwd;
#endif
    if (last_sep) {
        size_t prefix_len = (size_t)(last_sep - input_path + 1);
        if (prefix_len + 12 >= sizeof(dir))
            axis_fatal("path too long for cache directory");
        memcpy(dir, input_path, prefix_len);
        snprintf(dir + prefix_len, sizeof(dir) - prefix_len, "__axcache__");
    } else {
        snprintf(dir, sizeof(dir), "__axcache__");
    }

    struct stat st;
    if (stat(dir, &st) != 0) {
        if (axis_mkdir(dir) != 0)
            fprintf(stderr, "warning: could not create cache directory '%s'\n", dir);
    }
}

/* ═════════════════════════════════════════════════════════════
 * Build cache path for a given input file
 *
 * e.g. "examples/hello.axis" → "examples/__axcache__/hello-1.3.1.exe",
 * and next to it "hello-1.3.1.exe.sources", see write_source_list().
 *
 * The version is part of the name, so that a new compiler does not run
 * programs that an old one has built.
 * ═════════════════════════════════════════════════════════════ */

/* Cache always uses the host OS format */
#ifdef _WIN32
#define CACHE_EXE_EXT ".exe"
#else
#define CACHE_EXE_EXT ""
#endif

static void build_cache_path(const char *input_path, const char *cache_ext,
                             char *out, size_t out_size) {
    /* Extract directory and basename */
    const char *last_sep = strrchr(input_path, PATH_SEP);
#ifdef _WIN32
    const char *last_fwd = strrchr(input_path, '/');
    if (last_fwd && (!last_sep || last_fwd > last_sep)) last_sep = last_fwd;
#endif

    const char *basename = last_sep ? last_sep + 1 : input_path;
    size_t prefix_len = last_sep ? (size_t)(last_sep - input_path + 1) : 0;

    /* Strip .axis extension */
    const char *dot = strrchr(basename, '.');
    size_t name_len = dot ? (size_t)(dot - basename) : strlen(basename);

    int n;
    if (prefix_len > 0) {
        n = snprintf(out, out_size, "%.*s__axcache__%c%.*s-" AXIS_VERSION_STR "%s",
                     (int)prefix_len, input_path, PATH_SEP,
                     (int)name_len, basename, cache_ext);
    } else {
        n = snprintf(out, out_size, "__axcache__%c%.*s-" AXIS_VERSION_STR "%s",
                     PATH_SEP, (int)name_len, basename, cache_ext);
    }
    if (n < 0 || (size_t)n >= out_size)
        axis_fatal("cache path too long (input: '%s')", input_path);
}

/* ═════════════════════════════════════════════════════════════
 * Which source files is a cached program made of?
 *
 * The list has a line for the program itself, for the main file and for every
 * file that is imported:
 *
 *   <size> <hash of the content> <path from the folder of the main file>
 *
 * and "end" in the last line.  The cached program is only used if all these
 * files are still the same.
 * ═════════════════════════════════════════════════════════════ */

static uint64_t hash_of(const void *data, size_t len) {       /* FNV-1a */
    const unsigned char *bytes = data;
    uint64_t hash = 0xcbf29ce484222325u;
    for (size_t i = 0; i < len; i++)
        hash = (hash ^ bytes[i]) * 0x100000001b3u;
    return hash;
}

typedef struct {
    const char *path;
    size_t      len;
    uint64_t    hash;
} Program;

static void write_list_line(FILE *f, size_t len, uint64_t hash,
                            const char *name) {
    fprintf(f, "%llu %016llx %s\n", (unsigned long long)len,
            (unsigned long long)hash, name);
}

static void write_source_list(const char *list_path, const Program *program,
                              const Modules *modules) {
    FILE *f = fopen(list_path, "wb");
    if (!f) return;     /* then the script is compiled again next time */

    size_t folder_len = path_folder_len(modules->first->file.path);
    write_list_line(f, program->len, program->hash, program->path + folder_len);
    for (const Module *m = modules->first; m; m = m->next)
        write_list_line(f, m->text_len, hash_of(m->file.text, m->text_len),
                        m->file.path + folder_len);
    fprintf(f, "end\n");
    fclose(f);
}

/* line is a line of the list, without the line break.  expected_path is the
 * file it has to be about, NULL for imported files. */
static bool file_is_unchanged(const char *input_path, const char *line,
                              const char *expected_path) {
    unsigned long long len, hash;
    int at = 0;
    if (sscanf(line, "%llu %llx%n", &len, &hash, &at) != 2 || line[at] != ' ')
        return false;
    const char *name       = line + at + 1;
    size_t      folder_len = path_folder_len(input_path);
    if (expected_path && strcmp(name, expected_path + folder_len) != 0)
        return false;

    Arena arena;
    arena_init(&arena);
    size_t size = folder_len + strlen(name) + 1, text_len = 0;
    char  *path = arena_alloc(&arena, size);
    snprintf(path, size, "%.*s%s", (int)folder_len, input_path, name);

    bool  same = false;
    FILE *f    = fopen(path, "rb");
    if (f) {
        const char *error;
        const char *text = file_read(&arena, f, &text_len, &error);
        same = text && text_len == len && hash_of(text, text_len) == hash;
        fclose(f);
    }
    arena_free(&arena);
    return same;
}

static bool cache_is_fresh(const char *input_path, const char *exe_path,
                           const char *list_path) {
    const char *expected[] = { exe_path, input_path };
    FILE *f = fopen(list_path, "rb");
    if (!f) return false;

    bool is_complete = false;
    char line[4096];
    for (int count = 0; fgets(line, sizeof(line), f); count++) {
        char *end = strchr(line, '\n');
        if (!end) break;
        *end = '\0';
        if (strcmp(line, "end") == 0) {
            is_complete = count >= 2;
            break;
        }
        if (!file_is_unchanged(input_path, line, count < 2 ? expected[count] : NULL))
            break;
    }
    fclose(f);
    return is_complete;
}

/* ═════════════════════════════════════════════════════════════
 * Run an executable and return its exit code
 * ═════════════════════════════════════════════════════════════ */

static int run_executable(const char *path, bool verbose) {
    fflush(stderr);
    console_end_utf8();
    if (verbose) {
        fprintf(stderr, "[axis] running '%s'...\n", path);
    }

#ifdef _WIN32
    /* On Windows, use _spawnl to run and wait */
    intptr_t rc = _spawnl(_P_WAIT, path, path, NULL);
    if (rc == -1) {
        fprintf(stderr, "error: cannot execute '%s': %s\n", path, strerror(errno));
        return 1;
    }
    return (int)rc;
#else
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "error: fork failed: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        execl(path, path, NULL);
        fprintf(stderr, "error: exec failed: %s\n", strerror(errno));
        _exit(127);
    }
    int status;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 1;
#endif
}

/* ═════════════════════════════════════════════════════════════
 * atexit() cleanup handler
 *
 * Guards against resource leaks when sem_error() or axis_fatal()
 * call exit() before compile_to_exe() can reach its cleanup.
 * ═════════════════════════════════════════════════════════════ */

static Arena *g_arena = NULL;

static void axis_cleanup(void)
{
    if (g_arena) { arena_free(g_arena); g_arena = NULL; }
}

/* ═════════════════════════════════════════════════════════════
 * Compile pipeline (shared by run + build)
 * list_path: where to write the list of source files, or NULL
 * cache_path: the name that the program gets later, for this list
 * Returns 0 on success, nonzero on error.
 * ═════════════════════════════════════════════════════════════ */

static int compile_to_exe(const char *input_path, const char *output_path,
                          const char *list_path, const char *cache_path,
                          const Options *opts) {

    /* ── Arena ──────────────────────────────────────────── */
    Arena arena;
    arena_init(&arena);

    /* Register atexit cleanup so exit() from sem_error / axis_fatal
     * still frees heap resources.  Every return below uses axis_cleanup()
     * too, because freeing them here would free them twice. */
    g_arena = &arena;

    /* ── Lexer, parser and imports ──────────────────────── */
    Modules modules;
    modules_init(&modules, &arena);
    modules.dump_tokens = opts->dump_tokens;
    modules.dump_ast    = opts->dump_ast;
    modules.verbose     = opts->verbose;

    ASTProgram *ast = modules_load(&modules, input_path);
    if (!ast) {
        axis_cleanup();
        return 1;
    }
    if (opts->verbose) {
        fprintf(stderr, "[axis] %d functions, %d top-level statements\n",
                ast->func_count, ast->stmt_count);
    }

    /* ── Mode checks ────────────────────────────────────── */
    if (opts->command == CMD_RUN && ast->mode == MODE_COMPILE) {
        fprintf(stderr,
            "error: '%s' is a compile-mode file.\n\n"
            "  This file uses 'mode compile' and cannot be run as a script.\n"
            "  Use 'axis build %s -o output' to compile it.\n",
            input_path, input_path);
        axis_cleanup();
        return 1;
    }

    if (opts->command == CMD_BUILD && ast->mode == MODE_SCRIPT) {
        fprintf(stderr,
            "error: '%s' is a script-mode file.\n\n"
            "  This file uses 'mode script' and is meant to be run, not compiled.\n"
            "  Use 'axis run %s' to execute it.\n",
            input_path, input_path);
        axis_cleanup();
        return 1;
    }

    /* ── Semantic analysis ──────────────────────────────── */
    if (opts->verbose) fprintf(stderr, "[axis] analyzing...\n");

    Semantic sem;
    semantic_init(&sem, &arena);

    int sem_result = semantic_analyze(&sem, ast);
    if (sem_result != 0) {
        fprintf(stderr, "error: semantic analysis failed (%d error%s)\n",
                sem_result, sem_result == 1 ? "" : "s");
        axis_cleanup();
        return 1;
    }

    if (opts->verbose) fprintf(stderr, "[axis] semantic analysis OK\n");

    /* ── IR generation ──────────────────────────────────── */
    if (opts->verbose) fprintf(stderr, "[axis] generating IR...\n");

    IRProgram ir;
    ir_program_init(&ir, &arena);
    ir_generate(&ir, ast);

    /* ── Optimization passes ────────────────────────────── */
    OptLevel level = opts->opt_level;
    if (ast->mode == MODE_SCRIPT) {
        /* The -O options are for compile mode only */
        level = ssa_optimize_script(&ir, &arena, opts->verbose);
    } else if (level == OPT_O0) {
        /* O0: no needless jumps and no unreachable code */
        if (opts->verbose)
            fprintf(stderr, "[axis] -O0: minimal passes\n");
        for (int i = 0; i < ir.func_count; i++)
            opt_clean_jumps(&ir.funcs[i], false);
    } else {
        /* O1+: full SSA pipeline */
        if (opts->verbose)
            fprintf(stderr, "[axis] running SSA optimization pipeline (-O%s)...\n",
                    level == OPT_O1 ? "1" :
                    level == OPT_O2 ? "2" :
                    level == OPT_O3 ? "3" : "s");
        ssa_optimize(&ir, level, &arena, opts->verbose);
    }

    if (opts->dump_ir) ir_dump(&ir, stderr);
    if (opts->verbose) {
        fprintf(stderr, "[axis] %d IR functions, %d strings\n",
                ir.func_count, ir.str_count);
    }

    /* ── x86-64 code generation ─────────────────────────── */
    if (opts->verbose) fprintf(stderr, "[axis] generating x86-64 code...\n");

    X64Ctx x64;
    memset(&x64, 0, sizeof(x64));
    x64.opt_level = level;
    x64_codegen(&x64, &ir, &arena);

    if (opts->dump_x64) x64_dump(&x64, stderr);
    if (opts->verbose) {
        fprintf(stderr, "[axis] code: %d bytes, rdata: %d bytes, %d relocs\n",
                x64.code.len, x64.rdata_len, x64.reloc_count);
    }

    /* ── Determine output format ───────────────────────── */
    OutputFormat fmt = opts->format;
    if (fmt == FMT_DEFAULT) {
#ifdef _WIN32
        fmt = FMT_PE;
#else
        fmt = FMT_ELF;
#endif
    }

    Program program = { cache_path, 0, 0 };
    if (fmt == FMT_PE) {
        /* ── PE generation ──────────────────────────────── */
        if (opts->verbose) fprintf(stderr, "[axis] generating PE...\n");

        PECtx pe;
        memset(&pe, 0, sizeof(pe));

        int pe_result = pe_write(&pe, &x64);
        if (pe_result != 0) {
            fprintf(stderr, "error: PE generation failed\n");
            axis_cleanup();
            return 1;
        }

        if (opts->verbose) fprintf(stderr, "[axis] PE image: %d bytes\n", pe.len);

        int save_result = pe_save(&pe, output_path);
        if (save_result != 0) {
            fprintf(stderr, "error: cannot write '%s'\n", output_path);
            pe_free(&pe); axis_cleanup();
            return 1;
        }

        if (opts->verbose) fprintf(stderr, "[axis] wrote '%s'\n", output_path);
        program.len  = (size_t)pe.len;
        program.hash = hash_of(pe.buf, program.len);
        pe_free(&pe);
    } else {
        /* ── ELF generation ─────────────────────────────── */
        if (opts->verbose) fprintf(stderr, "[axis] generating ELF64...\n");

        ELFCtx elf;
        memset(&elf, 0, sizeof(elf));

        int elf_result = elf_write(&elf, &x64);
        if (elf_result != 0) {
            fprintf(stderr, "error: ELF generation failed\n");
            axis_cleanup();
            return 1;
        }

        if (opts->verbose) fprintf(stderr, "[axis] ELF image: %d bytes\n", elf.len);

        int save_result = elf_save(&elf, output_path);
        if (save_result != 0) {
            fprintf(stderr, "error: cannot write '%s'\n", output_path);
            elf_free(&elf); axis_cleanup();
            return 1;
        }

        if (opts->verbose) fprintf(stderr, "[axis] wrote '%s'\n", output_path);
        program.len  = (size_t)elf.len;
        program.hash = hash_of(elf.buf, program.len);
        elf_free(&elf);
    }

    if (list_path) write_source_list(list_path, &program, &modules);

    /* ── Cleanup ────────────────────────────────────────── */
    axis_cleanup();

    return 0;
}

/* ═════════════════════════════════════════════════════════════
 * Run a script: compile it, unless the cached program is still right
 * ═════════════════════════════════════════════════════════════ */

static int run_script(const Options *opts)
{
    char cache_path[1024], list_path[1024];
    build_cache_path(opts->input_file, CACHE_EXE_EXT, cache_path, sizeof(cache_path));
    build_cache_path(opts->input_file, CACHE_EXE_EXT ".sources", list_path,
                     sizeof(list_path));

    if (cache_is_fresh(opts->input_file, cache_path, list_path)) {
        if (opts->verbose)
            fprintf(stderr, "[axis] cache hit: '%s'\n", cache_path);
        return run_executable(cache_path, opts->verbose);
    }

    /* The same script may be running or starting somewhere else, so the new
     * files get names of their own first. */
    char ext[64], new_path[1024], new_list[1024];
    snprintf(ext, sizeof(ext), ".%d" CACHE_EXE_EXT, (int)axis_getpid());
    build_cache_path(opts->input_file, ext, new_path, sizeof(new_path));
    snprintf(ext, sizeof(ext), ".%d.sources", (int)axis_getpid());
    build_cache_path(opts->input_file, ext, new_list, sizeof(new_list));

    ensure_cache_dir(opts->input_file);
    int rc = compile_to_exe(opts->input_file, new_path, new_list, cache_path, opts);
    if (rc != 0) return rc;

    /* A list that does not belong to the program has no effect, because it
     * contains the hash of its program. */
    if (file_replace(new_path, cache_path)) {
        if (!file_replace(new_list, list_path)) remove(new_list);
        return run_executable(cache_path, opts->verbose);
    }
    remove(new_list);
    rc = run_executable(new_path, opts->verbose);
    remove(new_path);
    return rc;
}

/* ═════════════════════════════════════════════════════════════
 * Is this a script?  Looks for the mode line without parsing the file.
 * ═════════════════════════════════════════════════════════════ */

static bool is_script(const char *text) {
    const char *p = text;
    if (strncmp(p, UTF8_BOM, 3) == 0) p += 3;
    for (;;) {
        p += strspn(p, " \t\r\n");
        /* Imports belong below the mode, the parser reports the mistake */
        if (*p == '#' || strncmp(p, "//", 2) == 0 || strncmp(p, "import ", 7) == 0)
            p += strcspn(p, "\n");
        else
            break;
    }
    if (strncmp(p, "mode", 4) != 0 || (p[4] != ' ' && p[4] != '\t')) return false;
    p += 4;
    p += strspn(p, " \t");
    return strncmp(p, "compile", 7) != 0;       /* "mode skript" is an error */
}

/* Returns false after an error message if the file cannot be read. */
static bool find_mode(const char *path, ProgramMode *mode) {
    Arena arena;
    arena_init(&arena);
    size_t      len;
    const char *text = NULL, *error = NULL;
    FILE       *f = fopen(path, "rb");
    if (f) {
        text = file_read(&arena, f, &len, &error);
        fclose(f);
    } else {
        error = strerror(errno);
    }
    if (text) *mode = is_script(text) ? MODE_SCRIPT : MODE_COMPILE;
    else      fprintf(stderr, "error: cannot open '%s': %s\n", path, error);
    arena_free(&arena);
    return text != NULL;
}

/* ═════════════════════════════════════════════════════════════
 * Derive default output path from input (strip .axis, add .exe)
 * ═════════════════════════════════════════════════════════════ */

static void default_output_path(const char *input, OutputFormat format,
                                char *out, size_t out_size) {
    const char *last_sep = strrchr(input, PATH_SEP);
#ifdef _WIN32
    const char *last_fwd = strrchr(input, '/');
    if (last_fwd && (!last_sep || last_fwd > last_sep)) last_sep = last_fwd;
#endif
    const char *basename = last_sep ? last_sep + 1 : input;
    const char *dot = strrchr(basename, '.');
    size_t prefix_len = last_sep ? (size_t)(last_sep - input + 1) : 0;
    size_t name_len = dot ? (size_t)(dot - basename) : strlen(basename);

    /* Determine extension based on format */
    OutputFormat fmt = format;
    if (fmt == FMT_DEFAULT) {
#ifdef _WIN32
        fmt = FMT_PE;
#else
        fmt = FMT_ELF;
#endif
    }
    const char *ext = (fmt == FMT_PE) ? ".exe" : "";

    int n = snprintf(out, out_size, "%.*s%.*s%s",
                     (int)prefix_len, input,
                     (int)name_len, basename, ext);
    if (n < 0 || (size_t)n >= out_size)
        axis_fatal("output path too long (input: '%s')", input);
}

/* ═════════════════════════════════════════════════════════════
 * Check file (axis check)
 * Runs lexer + parser + semantic analysis,
 * collecting and reporting ALL errors.
 * ═════════════════════════════════════════════════════════════ */

static int check_file(const char *input_path, const Options *opts) {
    Arena arena;
    arena_init(&arena);
    g_arena = &arena;

    /* ── Lexer, parser and imports ──────────────────────── */
    Modules modules;
    modules_init(&modules, &arena);
    modules.check_mode      = true;
    modules.main_from_stdin = opts->check_stdin;
    modules.check_unused    = opts->check_unused || opts->check_all;
    modules.dump_tokens     = opts->dump_tokens;
    modules.dump_ast        = opts->dump_ast;

    ASTProgram *ast = modules_load(&modules, input_path);
    if (!modules.first) {
        axis_cleanup();
        return 1;
    }
    int total_errors = modules.error_count;

    /* ── Semantic ─────────────────────────────────────── */
    if (ast) {
        Semantic sem;
        semantic_init(&sem, &arena);
        sem.check_mode   = true;
        sem.check_unused = opts->check_unused || opts->check_all;
        sem.check_dead   = opts->check_dead   || opts->check_all;

        semantic_analyze(&sem, ast);
        total_errors += sem.error_count;
    }

    /* ── Summary ──────────────────────────────────────── */
    if (total_errors == 0) {
        fprintf(stderr, "%s: OK\n", input_path);
    } else {
        fprintf(stderr, "\n%d error%s found in %s%s\n",
                total_errors, total_errors == 1 ? "" : "s", input_path,
                modules.first->next ? " and the files it imports" : "");
    }

    axis_cleanup();
    return total_errors > 0 ? 1 : 0;
}

/* ═════════════════════════════════════════════════════════════
 * Main
 * ═════════════════════════════════════════════════════════════ */

int main(int argc, char **argv) {
    diag_init();
    console_begin_utf8();
    atexit(axis_cleanup);

    Options opts;
    if (parse_args(argc, argv, &opts) != 0) {
        print_usage(argv[0]);
        return 1;
    }
    if (opts.command == CMD_HELP) {
        print_usage(argv[0]);
        return 0;
    }
    if (opts.command == CMD_VERSION) {
        print_version();
        return 0;
    }

    /* ── CMD_CHECK: syntax/semantic check ───────────────── */
    if (opts.command == CMD_CHECK) {
        return check_file(opts.input_file, &opts);
    }

    /* ── CMD_RUN: compile to cache, execute ─────────────── */
    if (opts.command == CMD_RUN) {
        /* Format flags are not supported in run mode */
        if (opts.format != FMT_DEFAULT) {
            fprintf(stderr,
                "%swarning: --pe/--elf flags are ignored in run mode.%s\n"
                "  Use 'axis build %s -o output --pe/--elf' to cross-compile.\n",
                diag_colors_enabled() ? "\033[33m" : "",
                diag_colors_enabled() ? "\033[0m"  : "",
                opts.input_file);
            opts.format = FMT_DEFAULT;
        }

        ProgramMode mode;
        if (!find_mode(opts.input_file, &mode)) return 1;
        if (mode == MODE_COMPILE) {
            fprintf(stderr,
                "error: '%s' is a compile-mode file.\n\n"
                "  This file uses 'mode compile' and cannot be run as a script.\n"
                "  Use 'axis build %s -o output' to compile it.\n",
                opts.input_file, opts.input_file);
            return 1;
        }

        return run_script(&opts);
    }

    /* ── CMD_BUILD: compile to specified output ─────────── */
    if (opts.command == CMD_BUILD) {
        char out_path[1024];
        if (opts.output_file) {
            if (snprintf(out_path, sizeof(out_path), "%s", opts.output_file) >= (int)sizeof(out_path))
                axis_fatal("output path too long");
        } else {
            default_output_path(opts.input_file, opts.format, out_path, sizeof(out_path));
        }

        int rc = compile_to_exe(opts.input_file, out_path, NULL, NULL, &opts);
        if (rc == 0) {
            fprintf(stderr, "%s -> %s\n", opts.input_file, out_path);
        }
        return rc;
    }

    /* ── CMD_NONE: auto-detect ──────────────────────────── */
    {
        ProgramMode mode;
        if (!find_mode(opts.input_file, &mode)) return 1;

        if (mode == MODE_SCRIPT) {
            /* Format flags are not supported when running scripts */
            if (opts.format != FMT_DEFAULT) {
                fprintf(stderr,
                    "%swarning: --pe/--elf flags are ignored when running scripts.%s\n"
                    "  Use 'axis build %s -o output --pe/--elf' to cross-compile.\n",
                    diag_colors_enabled() ? "\033[33m" : "",
                    diag_colors_enabled() ? "\033[0m"  : "",
                    opts.input_file);
                opts.format = FMT_DEFAULT;
            }

            return run_script(&opts);
        } else {
            /* Compile mode → ask for output if not given */
            char out_path[1024];
            if (opts.output_file) {
                if (snprintf(out_path, sizeof(out_path), "%s", opts.output_file) >= (int)sizeof(out_path))
                    axis_fatal("output path too long");
            } else {
                char default_out[1024];
                default_output_path(opts.input_file, opts.format, default_out, sizeof(default_out));
                fprintf(stderr, "Output file [%s]: ", default_out);
                if (fgets(out_path, sizeof(out_path), stdin)) {
                    /* Trim newline */
                    size_t len = strlen(out_path);
                    while (len > 0 && (out_path[len-1] == '\n' || out_path[len-1] == '\r'))
                        out_path[--len] = '\0';
                    /* Blank → use default */
                    if (len == 0) {
                        snprintf(out_path, sizeof(out_path), "%s", default_out);
                    }
                } else {
                    snprintf(out_path, sizeof(out_path), "%s", default_out);
                }
            }

            int rc = compile_to_exe(opts.input_file, out_path, NULL, NULL, &opts);
            if (rc == 0) {
                fprintf(stderr, "%s -> %s\n", opts.input_file, out_path);
            }
            return rc;
        }
    }
}
