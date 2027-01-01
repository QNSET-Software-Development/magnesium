/* ========================================================================
 * The commands that work on scripts instead of running one: fmt indents
 * them, test runs a folder of them, and repl runs what is typed.
 * ======================================================================== */
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "magnesium.h"
#include "lsp.h"
#include "commands.h"

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
  #include <fcntl.h>
  #include <io.h>
#else
  #include <errno.h>
  #include <fcntl.h>
  #include <sys/wait.h>
  #include <time.h>
  #include <unistd.h>
  #ifdef __APPLE__
    #include <mach-o/dyld.h>
  #endif
#endif

bool errors_in_color(void) {
    const char *no_color = getenv("NO_COLOR");
    if (no_color && no_color[0]) return false;
#ifdef _WIN32
    HANDLE handle = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode = 0;
    if (handle == INVALID_HANDLE_VALUE || !GetConsoleMode(handle, &mode)) return false;
    if (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) return true;
    return SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
#else
    const char *term = getenv("TERM");
    if (term && strcmp(term, "dumb") == 0) return false;
    return isatty(STDERR_FILENO) != 0;
#endif
}

bool ends_with(const char *text, const char *suffix) {
    size_t length = strlen(text);
    size_t suffix_length = strlen(suffix);
    return length >= suffix_length && strcmp(text + length - suffix_length, suffix) == 0;
}

/* ========================================================================
 * Files
 * ======================================================================== */

/* Formats into a new heap string. */
static char *make_text(const char *format, ...) {
    va_list args;
    va_start(args, format);
    int length = vsnprintf(NULL, 0, format, args);
    va_end(args);
    if (length < 0) mg_fatal("Cannot format a text.");
    char *text = (char *)mg_xmalloc((size_t)length + 1);
    va_start(args, format);
    vsnprintf(text, (size_t)length + 1, format, args);
    va_end(args);
    return text;
}

/* The rest of a file, or NULL when out of memory or unreadable. */
static char *read_stream(FILE *file, size_t *out_length) {
    size_t capacity = 4096;
    size_t length = 0;
    char *text = (char *)malloc(capacity);
    while (text) {
        length += fread(text + length, 1, capacity - 1 - length, file);
        if (length + 1 < capacity) break;
        char *grown = capacity > SIZE_MAX / 2 ? NULL : (char *)realloc(text, capacity * 2);
        if (!grown) {
            free(text);
            return NULL;
        }
        text = grown;
        capacity *= 2;
    }
    if (!text) return NULL;
    if (ferror(file)) {
        free(text);
        return NULL;
    }
    text[length] = '\0';
    *out_length = length;
    return text;
}

char *read_script(const char *path, int *exit_code) {
    bool from_stdin = strcmp(path, "-") == 0;
    FILE *file = from_stdin ? stdin : mg_fopen(path, "rb");
    if (!file) {
        fprintf(stderr, "error: Cannot open \"%s\".\n", path);
        *exit_code = 74;
        return NULL;
    }
    size_t length = 0;
    char *text = read_stream(file, &length);
    if (!from_stdin) fclose(file);
    if (!text) {
        if (from_stdin) fprintf(stderr, "error: Cannot read standard input.\n");
        else fprintf(stderr, "error: Cannot read \"%s\".\n", path);
        *exit_code = 74;
        return NULL;
    }
    if (memchr(text, '\0', length)) {
        if (from_stdin) fprintf(stderr, "error: Standard input contains a NUL byte.\n");
        else fprintf(stderr, "error: \"%s\" contains a NUL byte.\n", path);
        free(text);
        *exit_code = 65;
        return NULL;
    }
    return text;
}

static bool is_folder(const char *path) {
    return mg_file_exists(path, false) && !mg_file_exists(path, true);
}

typedef struct {
    char **items;
    int count;
    int capacity;
} Paths;

static void add_path(Paths *paths, char *path) {
    if (paths->count == paths->capacity) {
        paths->capacity = paths->capacity < 16 ? 16 : paths->capacity * 2;
        paths->items = (char **)mg_xrealloc(paths->items,
                                            sizeof(char *) * (size_t)paths->capacity);
    }
    paths->items[paths->count++] = path;
}

static void free_paths(Paths *paths) {
    for (int i = 0; i < paths->count; i++) free(paths->items[i]);
    free(paths->items);
    memset(paths, 0, sizeof(*paths));
}

static int compare_paths(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

typedef struct {
    const char *folder;
    const char *prefix;     /* what the name of a file has to start with */
    Paths *files;
    Paths folders;
} FolderVisit;

static void visit_entry(const char *name, bool is_directory, void *userdata) {
    FolderVisit *visit = (FolderVisit *)userdata;
    if (name[0] == '.' || strcmp(name, "node_modules") == 0) return;
    if (!is_directory && (!ends_with(name, ".mg") ||
                          strncmp(name, visit->prefix, strlen(visit->prefix)) != 0)) return;
    const char *folder = visit->folder;
    char last = folder[0] ? folder[strlen(folder) - 1] : '/';
    char *path = strcmp(folder, ".") == 0
                     ? make_text("%s", name)
                     : make_text("%s%s%s", folder, last == '/' || last == '\\' ? "" : "/", name);
    add_path(is_directory ? &visit->folders : visit->files, path);
}

/* Adds the scripts of a folder and the folders in it whose names start with
   `prefix`, in the order of their paths. */
static void add_scripts(Paths *files, const char *folder, const char *prefix) {
    int first = files->count;
    Paths pending = {0};
    add_path(&pending, make_text("%s", folder));
    while (pending.count > 0) {
        char *next = pending.items[--pending.count];
        FolderVisit visit = {next, prefix, files, {0}};
        mg_list_directory(next, visit_entry, &visit);
        for (int i = 0; i < visit.folders.count; i++) add_path(&pending, visit.folders.items[i]);
        free(visit.folders.items);
        free(next);
    }
    free(pending.items);
    if (files->count > first) {
        qsort(files->items + first, (size_t)(files->count - first), sizeof(char *),
              compare_paths);
    }
}

/* ========================================================================
 * fmt
 * ======================================================================== */

/* Whether the source parses. Prints what is wrong when it does not. */
static bool check_syntax(const char *source, const char *path) {
    MgDiagSource frame;
    mg_diag_begin(&frame, source, path);
    bool had_error = false;
    ast_free(parse(source, &had_error));
    mg_diag_end(&frame);
    int count = 0;
    MgDiagnostic *errors = mg_diag_take(&count);
    bool color = errors_in_color();
    for (int i = 0; i < count; i++) {
        if (i > 0) fputc('\n', stderr);
        mg_diag_print(stderr, &errors[i], "error", color);
    }
    mg_diag_free(errors, count);
    return !had_error;
}

static bool write_text(const char *path, const char *text) {
    FILE *file = mg_fopen(path, "wb");
    if (!file) return false;
    size_t length = strlen(text);
    bool written = fwrite(text, 1, length, file) == length;
    return fclose(file) == 0 && written;
}

static bool write_stdout(const char *text) {
#ifdef _WIN32
    /* The text has its own line endings. */
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    fputs(text, stdout);
    return fflush(stdout) == 0;
}

int fmt_command(int argc, char **argv) {
    bool check_only = false;
    Paths files = {0};
    int result = 0;
    for (int i = 0; i < argc && result == 0; i++) {
        const char *path = argv[i];
        if (strcmp(path, "-c") == 0 || strcmp(path, "--check") == 0) {
            check_only = true;
        } else if (path[0] == '-' && path[1]) {
            fprintf(stderr, "error: fmt has no option \"%s\".\n", path);
            result = 1;
        } else if (is_folder(path)) {
            int before = files.count;
            add_scripts(&files, path, "");
            if (files.count == before) {
                fprintf(stderr, "error: No .mg files in \"%s\".\n", path);
                result = 1;
            }
        } else {
            add_path(&files, make_text("%s", path));
        }
    }
    if (result == 0 && files.count == 0) {
        fprintf(stderr, "error: fmt needs a file or a folder. A dot is the current folder.\n");
        result = 1;
    }

    int changed = 0;
    int error = 0;
    for (int i = 0; result == 0 && i < files.count; i++) {
        const char *path = files.items[i];
        bool from_stdin = strcmp(path, "-") == 0;
        char *source = read_script(path, &error);
        if (!source) continue;
        /* Without its syntax errors fixed, the blocks of a file are a guess. */
        if (!check_syntax(source, from_stdin ? "<stdin>" : path)) {
            free(source);
            error = 65;
            continue;
        }
        char *formatted = mg_format_source(source, NULL);
        if (!formatted) mg_fatal("Out of memory formatting a file.");
        bool differs = strcmp(source, formatted) != 0;
        if (differs) changed++;
        if (from_stdin && !check_only) {
            if (!write_stdout(formatted)) error = 74;
        } else if (differs && check_only) {
            printf("Not formatted: %s\n", from_stdin ? "<stdin>" : path);
        } else if (differs && write_text(path, formatted)) {
            printf("Formatted %s\n", path);
        } else if (differs) {
            fprintf(stderr, "error: Cannot write \"%s\".\n", path);
            write_text(path, source);
            error = 74;
        }
        free(formatted);
        free(source);
    }
    if (result == 0) result = error;
    if (result == 0 && check_only && changed > 0) result = 1;
    free_paths(&files);
    return result;
}

/* ========================================================================
 * test
 * ======================================================================== */

/* How a script that ran in a process of its own ended. */
typedef struct {
    bool started;
    bool timed_out;
    bool crashed;
    int exit_code;
    char *output;      /* what it printed, and then its errors */
} TestRun;

#ifdef _WIN32
/* Appends `argument` to a command line so that the program reads it back
   unchanged. */
static void append_argument(char **line, const char *argument) {
    size_t used = strlen(*line);
    char *out = (char *)mg_xrealloc(*line, used + strlen(argument) * 2 + 4);
    *line = out;
    out += used;
    if (used > 0) *out++ = ' ';
    *out++ = '"';
    size_t slashes = 0;
    for (const char *c = argument; *c; c++) {
        if (*c == '"') {
            for (; slashes > 0; slashes--) *out++ = '\\';
            *out++ = '\\';
        }
        slashes = *c == '\\' ? slashes + 1 : 0;
        *out++ = *c;
    }
    for (; slashes > 0; slashes--) *out++ = '\\';
    *out++ = '"';
    *out = '\0';
}

/* A new file that goes away when it is closed, and that a child can use. */
static HANDLE temporary_file(void) {
    wchar_t folder[MAX_PATH + 1];
    wchar_t name[MAX_PATH + 1];
    DWORD length = GetTempPathW(MAX_PATH + 1, folder);
    if (length == 0 || length > MAX_PATH || !GetTempFileNameW(folder, L"mg", 0, name)) {
        return INVALID_HANDLE_VALUE;
    }
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    return CreateFileW(name, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inherit,
                       CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
}

static void append_file(char **text, size_t *length, HANDLE file) {
    SetFilePointer(file, 0, NULL, FILE_BEGIN);
    for (;;) {
        *text = (char *)mg_xrealloc(*text, *length + 4097);
        DWORD count = 0;
        if (!ReadFile(file, *text + *length, 4096, &count, NULL) || count == 0) break;
        *length += count;
    }
    (*text)[*length] = '\0';
}

static char *program_path(void) {
    wchar_t *wide = (wchar_t *)mg_xmalloc(sizeof(wchar_t) * 32768);
    DWORD length = GetModuleFileNameW(NULL, wide, 32768);
    char *path = length > 0 && length < 32768 ? mg_from_wide(wide) : NULL;
    free(wide);
    return path;
}

static TestRun run_script(const char *program, const char *path, uint32_t timeout_ms) {
    TestRun run = {0};
    char number[16];
    snprintf(number, sizeof(number), "%u", (unsigned)timeout_ms);
    char *line = make_text("%s", "");
    append_argument(&line, program);
    append_argument(&line, "--timeout");
    append_argument(&line, number);
    append_argument(&line, path);
    wchar_t *wide = mg_to_wide(line);
    free(line);

    HANDLE output = temporary_file();
    HANDLE errors = temporary_file();
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    HANDLE input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &inherit, OPEN_EXISTING, 0, NULL);
    STARTUPINFOW startup;
    memset(&startup, 0, sizeof(startup));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input;
    startup.hStdOutput = output;
    startup.hStdError = errors;
    PROCESS_INFORMATION process;
    run.started = wide && output != INVALID_HANDLE_VALUE && errors != INVALID_HANDLE_VALUE &&
                  CreateProcessW(NULL, wide, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &process);
    free(wide);
    if (run.started) {
        /* The script stops itself; this is for one that waits in a call. */
        DWORD wait = timeout_ms < INFINITE - 2001 ? (DWORD)timeout_ms + 2000 : INFINITE - 1;
        if (WaitForSingleObject(process.hProcess, wait) == WAIT_TIMEOUT) {
            run.timed_out = true;
            TerminateProcess(process.hProcess, 1);
            WaitForSingleObject(process.hProcess, INFINITE);
        }
        DWORD code = 0;
        GetExitCodeProcess(process.hProcess, &code);
        run.exit_code = (int)code;
        run.crashed = code >= 0xC0000000u;
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        size_t length = 0;
        append_file(&run.output, &length, output);
        append_file(&run.output, &length, errors);
    }
    if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
    if (output != INVALID_HANDLE_VALUE) CloseHandle(output);
    if (errors != INVALID_HANDLE_VALUE) CloseHandle(errors);
    return run;
}
#else
static char *program_path(void) {
    char path[4096];
#ifdef __APPLE__
    uint32_t size = sizeof(path);
    return _NSGetExecutablePath(path, &size) == 0 ? make_text("%s", path) : NULL;
#else
    ssize_t length = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (length <= 0) return NULL;
    path[length] = '\0';
    return make_text("%s", path);
#endif
}

static void append_file(char **text, size_t *length, FILE *file) {
    rewind(file);
    size_t count = 0;
    char *part = read_stream(file, &count);
    if (!part) return;
    *text = (char *)mg_xrealloc(*text, *length + count + 1);
    memcpy(*text + *length, part, count + 1);
    *length += count;
    free(part);
}

static TestRun run_script(const char *program, const char *path, uint32_t timeout_ms) {
    TestRun run = {0};
    char number[16];
    snprintf(number, sizeof(number), "%u", (unsigned)timeout_ms);
    FILE *output = tmpfile();
    FILE *errors = tmpfile();
    pid_t child = output && errors ? fork() : -1;
    if (child == 0) {
        int input = open("/dev/null", O_RDONLY);
        if (input < 0 || dup2(input, STDIN_FILENO) < 0 ||
            dup2(fileno(output), STDOUT_FILENO) < 0 ||
            dup2(fileno(errors), STDERR_FILENO) < 0) _exit(127);
        char *arguments[] = {(char *)program, "--timeout", number, (char *)path, NULL};
        execv(program, arguments);
        _exit(127);
    }
    run.started = child > 0;
    if (run.started) {
        /* The script stops itself; this is for one that waits in a call. */
        struct timespec begin, now, pause = {0, 1000000};
        clock_gettime(CLOCK_MONOTONIC, &begin);
        int status = 0;
        for (;;) {
            pid_t done = waitpid(child, &status, run.timed_out ? 0 : WNOHANG);
            if (done == child || (done < 0 && errno != EINTR)) break;
            if (done < 0) continue;
            clock_gettime(CLOCK_MONOTONIC, &now);
            double passed = (double)(now.tv_sec - begin.tv_sec) * 1000.0 +
                            (double)(now.tv_nsec - begin.tv_nsec) / 1e6;
            if (passed > (double)timeout_ms + 2000.0) {
                run.timed_out = true;
                kill(child, SIGKILL);
            } else {
                nanosleep(&pause, NULL);
                if (pause.tv_nsec < 16000000) pause.tv_nsec *= 2;
            }
        }
        run.crashed = !run.timed_out && WIFSIGNALED(status);
        run.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        size_t length = 0;
        append_file(&run.output, &length, output);
        append_file(&run.output, &length, errors);
        if (!run.output) run.output = make_text("%s", "");
    }
    if (output) fclose(output);
    if (errors) fclose(errors);
    return run;
}
#endif

/* Makes texts comparable: one kind of line break and nothing blank at the
   end. */
static void normalize_output(char *text) {
    char *out = text;
    for (const char *in = text; *in; in++) {
        if (*in == '\r' && in[1] == '\n') continue;
        *out++ = *in;
    }
    while (out > text && strchr(" \t\r\n", out[-1])) out--;
    *out = '\0';
}

/* The output a test has to have: the text of name.expected beside the test or
   in the folder `expected` there. NULL when it has none. */
static char *read_expected(const char *path) {
    const char *name = path;
    for (const char *c = path; *c; c++) {
        if (*c == '/' || *c == '\\') name = c + 1;
    }
    int folder = (int)(name - path);
    int stem = (int)strlen(name) - (ends_with(name, ".mg") ? 3 : 0);
    static const char *const places[] = {"", "expected/"};
    for (int i = 0; i < 2; i++) {
        char *expected = make_text("%.*s%s%.*s.expected", folder, path, places[i], stem, name);
        char *text = NULL;
        FILE *file = mg_file_exists(expected, true) ? mg_fopen(expected, "rb") : NULL;
        if (file) {
            size_t length = 0;
            text = read_stream(file, &length);
            fclose(file);
        }
        free(expected);
        if (text) {
            normalize_output(text);
            return text;
        }
    }
    return NULL;
}

static void print_indented(const char *text) {
    while (*text) {
        int length = (int)strcspn(text, "\n");
        printf("    %.*s\n", length, text);
        text += length;
        if (*text) text++;
    }
}

/* Prints the first line in which two texts differ. */
static void print_difference(const char *expected, const char *output) {
    int line = 1;
    for (;;) {
        int expected_length = (int)strcspn(expected, "\n");
        int output_length = (int)strcspn(output, "\n");
        if (expected_length != output_length ||
            memcmp(expected, output, (size_t)expected_length) != 0 ||
            !expected[expected_length] != !output[output_length]) {
            printf("    Line %d differs.\n", line);
            printf("      expected: %.*s\n", expected_length, expected);
            printf("      printed:  %.*s\n", output_length, output);
            return;
        }
        if (!expected[expected_length]) return;
        expected += expected_length + 1;
        output += output_length + 1;
        line++;
    }
}

/* Runs one test. It passes when it prints what is expected or, without an
   expected output, when it ends without an error. */
static bool run_test(const char *program, const char *path, uint32_t timeout_ms, bool verbose) {
    TestRun run = run_script(program, path, timeout_ms);
    char *expected = read_expected(path);
    char reason[64] = "";
    if (!run.started) {
        snprintf(reason, sizeof(reason), "could not be started");
    } else if (run.timed_out) {
        snprintf(reason, sizeof(reason), "did not end in time");
    } else if (run.crashed) {
        snprintf(reason, sizeof(reason), "crashed");
    } else {
        normalize_output(run.output);
        if (expected && strcmp(expected, run.output) != 0) {
            snprintf(reason, sizeof(reason), "printed something else");
        } else if (!expected && run.exit_code != 0) {
            snprintf(reason, sizeof(reason), "ended with exit code %d", run.exit_code);
        }
    }
    if (!reason[0]) {
        if (verbose) printf("ok    %s\n", path);
    } else {
        printf("FAIL  %s: %s\n", path, reason);
        if (run.output && expected && !run.timed_out && !run.crashed) {
            print_difference(expected, run.output);
        } else if (run.output) {
            print_indented(run.output);
        }
    }
    fflush(stdout);
    free(run.output);
    free(expected);
    return !reason[0];
}

int test_command(int argc, char **argv) {
    bool verbose = false;
    uint32_t timeout_ms = 60000;
    Paths files = {0};
    int result = 0;
    bool has_path = false;
    for (int i = 0; i <= argc && result == 0; i++) {
        /* Without a path, the folder `tests` or else the current one. */
        if (i == argc && has_path) break;
        const char *path = i < argc ? argv[i] : is_folder("tests") ? "tests" : ".";
        if (i < argc && (strcmp(path, "-v") == 0 || strcmp(path, "--verbose") == 0)) {
            verbose = true;
            continue;
        }
        if (i < argc && strcmp(path, "--timeout") == 0) {
            if (i + 1 >= argc || !parse_whole_number(argv[i + 1], &timeout_ms)) {
                fprintf(stderr, "error: --timeout needs a whole number of milliseconds.\n");
                result = 1;
            }
            i++;
            continue;
        }
        if (path[0] == '-') {
            fprintf(stderr, "error: test has no option \"%s\".\n", path);
            result = 1;
            continue;
        }
        has_path = true;
        if (is_folder(path)) {
            int before = files.count;
            add_scripts(&files, path, "test_");
            if (files.count == before) {
                fprintf(stderr, "error: No files named test_*.mg in \"%s\".\n", path);
                result = 1;
            }
        } else if (mg_file_exists(path, true)) {
            add_path(&files, make_text("%s", path));
        } else {
            fprintf(stderr, "error: Cannot open \"%s\".\n", path);
            result = 74;
        }
    }
    char *program = result == 0 ? program_path() : NULL;
    if (result == 0 && !program) {
        fprintf(stderr, "error: Cannot find the magnesium executable.\n");
        result = 1;
    }
    if (result == 0) {
        int failed = 0;
        for (int i = 0; i < files.count; i++) {
            if (!run_test(program, files.items[i], timeout_ms, verbose)) failed++;
        }
        if (failed > 0) printf("%d passed, %d failed\n", files.count - failed, failed);
        else printf("%d passed\n", files.count);
        if (failed > 0) result = 1;
    }
    free(program);
    free_paths(&files);
    return result;
}

/* ========================================================================
 * repl
 * ======================================================================== */
bool input_is_terminal(void) {
#ifdef _WIN32
    DWORD mode = 0;
    return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) != 0;
#else
    return isatty(STDIN_FILENO) != 0;
#endif
}

/* The VM whose entry is running, for Ctrl+C to stop. */
static VM *volatile running_vm;

#ifdef _WIN32
static BOOL WINAPI stop_entry(DWORD event) {
    VM *vm = running_vm;
    if (event != CTRL_C_EVENT || !vm) return FALSE;
    vm_request_cancel(vm);
    return TRUE;
}
#else
static void stop_entry(int signal_number) {
    (void)signal_number;
    VM *vm = running_vm;
    if (vm) vm_request_cancel(vm);
}
#endif

/* Adds the next line of input to `text`. False at its end. */
static bool read_line(char **text, size_t *length, bool terminal) {
#ifdef _WIN32
    if (terminal) {
        /* The console only gives every character to the wide functions. */
        HANDLE console = GetStdHandle(STD_INPUT_HANDLE);
        wchar_t buffer[1024];
        size_t wide_length = 0;
        wchar_t *wide = NULL;
        for (;;) {
            DWORD count = 0;
            if (!ReadConsoleW(console, buffer, 1024, &count, NULL) || count == 0) break;
            wide = (wchar_t *)mg_xrealloc(wide, sizeof(wchar_t) * (wide_length + count + 1));
            memcpy(wide + wide_length, buffer, sizeof(wchar_t) * count);
            wide_length += count;
            wide[wide_length] = L'\0';
            if (wide[wide_length - 1] == L'\n') break;
        }
        /* Ctrl+Z at the start of a line ends the input. */
        char *line = wide && wide[0] != 26 ? mg_from_wide(wide) : NULL;
        free(wide);
        if (!line) return false;
        size_t added = strlen(line);
        *text = (char *)mg_xrealloc(*text, *length + added + 1);
        memcpy(*text + *length, line, added + 1);
        *length += added;
        free(line);
        return true;
    }
#endif
    (void)terminal;
    size_t before = *length;
    int c;
    while ((c = fgetc(stdin)) != EOF) {
        if (c == '\0') continue;
        *text = (char *)mg_xrealloc(*text, *length + 2);
        (*text)[(*length)++] = (char)c;
        (*text)[*length] = '\0';
        if (c == '\n') break;
    }
    return *length > before;
}

static bool is_blank(const char *text) {
    return text[strspn(text, " \t\r\n")] == '\0';
}

/* Reads lines until the blocks, brackets and strings opened in them are
   closed. Two blank lines in a row end an entry too, for a mistake that
   leaves one open. NULL at the end of the input. */
static char *read_entry(bool terminal) {
    char *text = NULL;
    size_t length = 0;
    int blank_lines = 0;
    for (;;) {
        if (terminal) {
            fputs(text ? "... " : "> ", stdout);
            fflush(stdout);
        }
        size_t line_start = length;
        if (!read_line(&text, &length, terminal)) {
            if (terminal) printf("\n");
            return text;
        }
        blank_lines = is_blank(text + line_start) ? blank_lines + 1 : 0;
        bool unfinished = false;
        free(mg_format_source(text, &unfinished));
        if (!unfinished || blank_lines >= 2) return text;
    }
}

/* Prints what an entry gave: strings in quotes, as inside a list, and only
   the error of a call that failed. */
static void print_results(const Value *results, int count) {
    int first = count == 2 && IS_NULL(results[0]) && IS_ERROR_OBJ(results[1]) ? 1 : 0;
    for (int i = first; i < count; i++) {
        if (i > first) fputc('\t', stdout);
        if (IS_STRING(results[i])) fputc('"', stdout);
        print_value(results[i]);
        if (IS_STRING(results[i])) fputc('"', stdout);
    }
    if (count > 0) fputc('\n', stdout);
    fflush(stdout);
}

static bool asks_to_exit(const char *text) {
    size_t start = strspn(text, " \t\r\n");
    return strncmp(text + start, "exit", 4) == 0 && is_blank(text + start + 4);
}

int repl_command(void) {
    VM *vm = vm_new();
    if (!vm) {
        fprintf(stderr, "error: Out of memory.\n");
        return 1;
    }
    vm->color_errors = errors_in_color();
    MgSession *session = mg_session_new(vm);
    bool terminal = input_is_terminal();
    if (terminal) printf("Magnesium v%s. Type exit to leave.\n", MG_VERSION_STRING);
#ifdef _WIN32
    SetConsoleCtrlHandler(stop_entry, TRUE);
#endif
    char *text;
    while ((text = read_entry(terminal)) != NULL && !asks_to_exit(text)) {
        if (!is_blank(text)) {
            Value results[256];
            int count = 0;
            vm_clear_cancel(vm);
            running_vm = vm;
#ifndef _WIN32
            void (*previous)(int) = signal(SIGINT, stop_entry);
#endif
            InterpretResult result = mg_session_run(session, text, results, 256, &count);
#ifndef _WIN32
            signal(SIGINT, previous);
#endif
            running_vm = NULL;
            if (result == INTERPRET_OK) print_results(results, count);
        }
        free(text);
    }
    free(text);
    mg_session_free(session);
    vm_delete(vm);
    return 0;
}
