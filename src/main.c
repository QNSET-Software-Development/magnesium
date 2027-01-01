/* ========================================================================
 * The magnesium command: runs a script (.mg), a bytecode file (.mgc) or
 * standard input (-); `build` compiles to .mgc, --check compiles without
 * running, and --lsp starts the language server. The other commands are in
 * commands.c.
 * ======================================================================== */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include "magnesium.h"
#include "lsp.h"

#include "commands.h"

#ifdef _WIN32
  #include <process.h>
#endif

static void print_usage(void) {
    printf("Magnesium v%s\n"
           "\n"
           "Usage:\n"
           "  magnesium [options] <script>   Run a .mg or .mgc file, or - for standard input\n"
           "  magnesium build <script>       Compile a script to bytecode (.mgc)\n"
           "  magnesium fmt <path>...        Indent scripts, or all scripts in a folder\n"
           "  magnesium test [path]...       Run the test_*.mg files of a folder\n"
           "  magnesium repl                 Run what is typed, line by line\n"
           "\n"
           "Options:\n"
           "  -c, --check            Compile without running, and show errors and warnings\n"
           "  -t, --time             Show how long the script ran\n"
           "  --timeout <ms>         Stop the script after <ms> milliseconds\n"
           "  --memory-limit <MB>    Stop the script when it needs more than <MB> megabytes\n"
           "  --lsp                  Start the language server\n"
           "  -v, --version          Show the version\n"
           "  -h, --help             Show this help\n"
           "\n"
           "fmt:\n"
           "  -c, --check            Name the files that are not formatted, and change none\n"
           "\n"
           "test:\n"
           "  -v, --verbose          Name the tests that pass too\n"
           "  --timeout <ms>         Stop a test after <ms> milliseconds instead of 60000\n",
           MG_VERSION_STRING);
}

static char *build_output_path(const char *source_path) {
    size_t length = strlen(source_path);
    bool replace_extension = ends_with(source_path, ".mg");
    size_t stem_length = replace_extension ? length - 3 : length;
    if (stem_length > SIZE_MAX - 5) return NULL;
    char *output = (char *)malloc(stem_length + 5);
    if (!output) return NULL;
    memcpy(output, source_path, stem_length);
    memcpy(output + stem_length, ".mgc", 5);
    return output;
}

bool parse_whole_number(const char *text, uint32_t *out) {
    if (!text || !*text) return false;
    uint64_t value = 0;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        value = value * 10 + (uint64_t)(*p - '0');
        if (value > UINT32_MAX) return false;
    }
    *out = (uint32_t)value;
    return true;
}

#ifdef _WIN32
/* The arguments main() gets are in the system code page, which cannot hold
   every file name. These are the same ones as UTF-8, kept until the program
   ends. NULL when out of memory. They come from the C runtime, since
   CommandLineToArgvW would load SHELL32.dll and make every launch slower. */
static char **utf8_arguments(int *argc) {
    if (_configure_wide_argv(_crt_argv_unexpanded_arguments) != 0) return NULL;
    int count = __argc;
    wchar_t **wide = __wargv;
    if (!wide) return NULL;
    char **argv = (char **)calloc((size_t)count + 1, sizeof(char *));
    for (int i = 0; argv && i < count; i++) {
        argv[i] = mg_from_wide(wide[i]);
        if (!argv[i]) argv = NULL;
    }
    if (argv) *argc = count;
    return argv;
}
#endif

int main(int argc, char **argv) {
#ifdef _WIN32
    char **utf8 = utf8_arguments(&argc);
    if (utf8) argv = utf8;
#endif
    if (argc < 2) {
        if (input_is_terminal()) return repl_command();
        print_usage();
        return 1;
    }
    const char *command = argv[1];
    if (strcmp(command, "fmt") == 0) return fmt_command(argc - 2, argv + 2);
    if (strcmp(command, "test") == 0) return test_command(argc - 2, argv + 2);
    if (strcmp(command, "repl") == 0) {
        if (argc == 2) return repl_command();
        fprintf(stderr, "error: repl takes no arguments.\n");
        return 1;
    }

    bool check_only = false;
    bool time_execution = false;
    bool has_timeout = false;
    uint32_t timeout_ms = 0;
    uint32_t memory_limit_mb = 0;
    const char *script_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "version") == 0) {
            printf("Magnesium v%s\n", MG_VERSION_STRING);
            return 0;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "help") == 0) {
            print_usage();
            return 0;
        } else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--check") == 0) {
            check_only = true;
        } else if (strcmp(argv[i], "--lsp") == 0) {
            return mg_lsp_run();
        } else if (strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--time") == 0) {
            time_execution = true;
        } else if (strcmp(argv[i], "--timeout") == 0) {
            if (i + 1 >= argc || !parse_whole_number(argv[i + 1], &timeout_ms)) {
                fprintf(stderr, "error: --timeout needs a whole number of milliseconds.\n");
                return 1;
            }
            has_timeout = true;
            i++;
        } else if (strcmp(argv[i], "--memory-limit") == 0) {
            if (i + 1 >= argc || !parse_whole_number(argv[i + 1], &memory_limit_mb) ||
                memory_limit_mb == 0 ||
                (size_t)memory_limit_mb * 1024 * 1024 / (1024 * 1024) != memory_limit_mb) {
                fprintf(stderr, "error: --memory-limit needs a whole number of megabytes, 1 or more.\n");
                return 1;
            }
            i++;
        } else if (strcmp(argv[i], "build") == 0) {
            if (i + 1 < argc) {
                const char *src_path = argv[i+1];
                if (i + 2 != argc) {
                    fprintf(stderr, "error: build takes one script path.\n");
                    return 1;
                }
                char *out_path = build_output_path(src_path);
                if (!out_path) {
                    fprintf(stderr, "error: Out of memory.\n");
                    return 1;
                }

                int read_error = 0;
                char *source = read_script(src_path, &read_error);
                if (!source) {
                    free(out_path);
                    return read_error;
                }
                VM *vm = vm_new();
                if (!vm) {
                    fprintf(stderr, "error: Out of memory.\n");
                    free(out_path);
                    free(source);
                    return 1;
                }
                vm->color_errors = errors_in_color();
                ObjFunction *func = vm_compile_named(vm, source, src_path);
                if (!func) {
                    vm_delete(vm);
                    free(out_path);
                    free(source);
                    return 65;
                }

                if (vm_save_bytecode(vm, func, out_path)) {
                    printf("Built %s\n", out_path);
                } else {
                    fprintf(stderr, "error: Cannot write %s.\n", out_path);
                    vm_delete(vm);
                    free(out_path);
                    free(source);
                    return 1;
                }
                vm_delete(vm);
                free(out_path);
                free(source);
                return 0;
            } else {
                fprintf(stderr, "error: build needs a script path.\n");
                return 1;
            }
        } else if (argv[i][0] == '-' && strcmp(argv[i], "-") != 0) {
            fprintf(stderr, "error: Unknown option \"%s\".\n", argv[i]);
            return 1;
        } else if (script_path) {
            fprintf(stderr, "error: Give one script path, not several.\n");
            return 1;
        } else {
            script_path = argv[i];
        }
    }

    if (!script_path) {
        fprintf(stderr, "error: No script given.\n");
        print_usage();
        return 1;
    }

    bool is_bytecode = ends_with(script_path, ".mgc");
    const char *name = strcmp(script_path, "-") == 0 ? "<stdin>" : script_path;
    char *source = NULL;
    if (!is_bytecode) {
        int read_error = 0;
        source = read_script(script_path, &read_error);
        if (!source) return read_error;
    }
    VM *vm = vm_new();
    if (!vm) {
        fprintf(stderr, "error: Out of memory.\n");
        return 1;
    }
    vm->color_errors = errors_in_color();
    if (has_timeout) vm_set_deadline(vm, timeout_ms);
    if (memory_limit_mb != 0) {
        vm_set_memory_limit(vm, (size_t)memory_limit_mb * 1024 * 1024);
    }

    ObjFunction *function = NULL;
    if (is_bytecode) {
        function = vm_load_bytecode(vm, script_path);
        if (!function) {
            fprintf(stderr, "error: Cannot load %s: %s\n", script_path, vm_last_error(vm));
            vm_delete(vm);
            return 1;
        }
    }
    InterpretResult result;
    if (check_only) {
        if (!is_bytecode) function = mg_check_file(vm, source, name);
        result = function ? INTERPRET_OK : INTERPRET_COMPILE_ERROR;
        if (function && !is_bytecode) mg_print_warnings(source, name, vm->color_errors);
        if (function) printf(is_bytecode ? "Bytecode OK\n" : "Syntax OK\n");
    } else {
        clock_t start = clock();
        result = is_bytecode ? vm_run_function(vm, function)
                             : vm_interpret_named(vm, source, name);
        clock_t end = clock();
        if (time_execution) {
            printf("\nExecution time: %.4f seconds\n",
                   (double)(end - start) / CLOCKS_PER_SEC);
        }
    }
    free(source);
    vm_delete(vm);

    switch (result) {
        case INTERPRET_COMPILE_ERROR: return 65;
        case INTERPRET_RUNTIME_ERROR: return 70;
        case INTERPRET_YIELD: return 70;
        case INTERPRET_OK: return 0;
    }
    return 0;
}
