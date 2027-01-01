/* ========================================================================
 * Magnesium Lexer / Scanner
 * Tokenizes source code into a stream of tokens. Also holds the
 * diagnostics that point errors into the source text (see magnesium.h).
 * ======================================================================== */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <wchar.h>
#include "magnesium.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#else
#include <dirent.h>
#include <unistd.h>
#endif

/* Some Windows editors start a UTF-8 file with a byte order mark, which is
   not part of the program. */
static const char *skip_byte_order_mark(const char *text) {
    return text && strncmp(text, "\xEF\xBB\xBF", 3) == 0 ? text + 3 : text;
}

void scanner_init(Scanner *scanner, const char *source) {
    source = skip_byte_order_mark(source);
    scanner->start = source;
    scanner->current = source;
    scanner->line = 1;
}

/* Character helpers */

static bool is_at_end(Scanner *scanner) {
    return *scanner->current == '\0';
}

static char advance(Scanner *scanner) {
    scanner->current++;
    return scanner->current[-1];
}

static char peek(Scanner *scanner) {
    return *scanner->current;
}

static char peek_next(Scanner *scanner) {
    if (is_at_end(scanner)) return '\0';
    return scanner->current[1];
}

static bool match(Scanner *scanner, char expected) {
    if (is_at_end(scanner)) return false;
    if (*scanner->current != expected) return false;
    scanner->current++;
    return true;
}

static bool is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

/* Token constructors */

static Token make_token(Scanner *scanner, MgTokenType type) {
    Token token;
    token.type = type;
    token.start = scanner->start;
    token.length = (int)(scanner->current - scanner->start);
    token.line = scanner->line;
    return token;
}

static Token error_token(Scanner *scanner, const char *message) {
    Token token;
    token.type = TOKEN_ERROR;
    token.start = message;
    token.length = (int)strlen(message);
    token.line = scanner->line;
    return token;
}

/* Whitespace and comments */

/* Returns false at a block comment that is never closed, with the scanner's
   start and line at its opening and nothing left to read. */
static bool skip_whitespace(Scanner *scanner) {
    for (;;) {
        char c = peek(scanner);
        switch (c) {
            case ' ':
            case '\r':
            case '\t':
                advance(scanner);
                break;
            case '\n':
                scanner->line++;
                advance(scanner);
                break;
            case '/':
                if (peek_next(scanner) == '/') {
                    const char *open = scanner->current;
                    int open_line = scanner->line;
                    advance(scanner); advance(scanner); /* consume // */
                    /* Block comment: //[[ ... ]]. Block comments do not nest;
                       the first ]] ends the comment. */
                    if (peek(scanner) == '[' && peek_next(scanner) == '[') {
                        advance(scanner); advance(scanner); /* consume [[ */
                        for (;;) {
                            if (is_at_end(scanner)) {
                                scanner->start = open;
                                scanner->line = open_line;
                                return false;
                            }
                            if (peek(scanner) == ']' && peek_next(scanner) == ']') {
                                advance(scanner); advance(scanner);
                                break;
                            }
                            if (peek(scanner) == '\n') scanner->line++;
                            advance(scanner);
                        }
                    } else {
                        /* Line comment: skip to end of line */
                        while (peek(scanner) != '\n' && !is_at_end(scanner)) {
                            advance(scanner);
                        }
                    }
                } else {
                    return true;
                }
                break;
            default:
                return true;
        }
    }
}

/* Keyword recognition */

static MgTokenType check_keyword(Scanner *scanner, int start, int length,
                               const char *rest, MgTokenType type) {
    if (scanner->current - scanner->start == start + length &&
        memcmp(scanner->start + start, rest, length) == 0) {
        return type;
    }
    return TOKEN_IDENTIFIER;
}

static MgTokenType identifier_type(Scanner *scanner) {
    int len = (int)(scanner->current - scanner->start);

    switch (scanner->start[0]) {
        case 'a':
            if (len > 1 && scanner->start[1] == 's' && len == 2)
                return TOKEN_AS;
            return check_keyword(scanner, 1, 2, "nd", TOKEN_AND);
        case 'b':
            return check_keyword(scanner, 1, 4, "reak", TOKEN_BREAK);
        case 'c':
            if (len == 5 && scanner->start[1] == 'a')
                return check_keyword(scanner, 2, 3, "tch", TOKEN_CATCH);
            if (len > 2 && scanner->start[1] == 'o' && scanner->start[2] == 'n') {
                if (len > 3) {
                    if (scanner->start[3] == 's')
                        return check_keyword(scanner, 4, 1, "t", TOKEN_CONST);
                    if (scanner->start[3] == 't')
                        return check_keyword(scanner, 4, 4, "inue", TOKEN_CONTINUE);
                }
            }
            break;
        case 'd':
            return check_keyword(scanner, 1, 4, "efer", TOKEN_DEFER);
        case 'e':
            if (len > 1) {
                switch (scanner->start[1]) {
                    case 'l':
                        if (len > 3 && scanner->start[2] == 's' && scanner->start[3] == 'e') {
                            if (len > 4 && scanner->start[4] == 'i')
                                return check_keyword(scanner, 5, 1, "f", TOKEN_ELSEIF);
                            return check_keyword(scanner, 2, 2, "se", TOKEN_ELSE);
                        }
                        break;
                    case 'n':
                        if (len == 3 && scanner->start[2] == 'd')
                            return TOKEN_END;
                        if (len == 4)
                            return check_keyword(scanner, 2, 2, "um", TOKEN_ENUM);
                        break;
                    case 'x':
                        return check_keyword(scanner, 2, 4, "port", TOKEN_EXPORT);
                }
            }
            break;
        case 'f':
            if (len > 1) {
                switch (scanner->start[1]) {
                    case 'a': return check_keyword(scanner, 2, 3, "lse", TOKEN_FALSE);
                    case 'n':
                        if (len == 2) return TOKEN_FN;
                        break;
                    case 'o': return check_keyword(scanner, 2, 1, "r", TOKEN_FOR);
                }
            }
            break;
        case 'i':
            if (len > 1) {
                switch (scanner->start[1]) {
                    case 'f':
                        if (len == 2) return TOKEN_IF;
                        break;
                    case 'm': return check_keyword(scanner, 2, 4, "port", TOKEN_IMPORT);
                    case 'n':
                        if (len == 2) return TOKEN_IN;
                        break;
                }
            }
            break;
        case 'l':
            if (len > 1) {
                switch (scanner->start[1]) {
                    case 'e': return check_keyword(scanner, 2, 1, "t", TOKEN_LET);
                    case 'o': return check_keyword(scanner, 2, 2, "op", TOKEN_LOOP);
                }
            }
            break;
        case 'n':
            if (len > 1 && scanner->start[1] == 'o') {
                if (len == 3 && scanner->start[2] == 't')
                    return TOKEN_NOT;
            }
            return check_keyword(scanner, 1, 3, "ull", TOKEN_NULL);
        case 'o':
            return check_keyword(scanner, 1, 1, "r", TOKEN_OR);
        case 'r':
            return check_keyword(scanner, 1, 5, "eturn", TOKEN_RETURN);
        case 's':
            return check_keyword(scanner, 1, 5, "truct", TOKEN_STRUCT);
        case 'w':
            return check_keyword(scanner, 1, 4, "hile", TOKEN_WHILE);
        case 't':
            if (len > 1) {
                switch (scanner->start[1]) {
                    case 'h': return check_keyword(scanner, 2, 2, "en", TOKEN_THEN);
                    case 'r':
                        if (len == 3 && scanner->start[2] == 'y') return TOKEN_TRY;
                        return check_keyword(scanner, 2, 2, "ue", TOKEN_TRUE);
                }
            }
            break;
    }
    return TOKEN_IDENTIFIER;
}

/* Literal scanners */

static Token scan_identifier(Scanner *scanner) {
    while (is_alpha(peek(scanner)) || is_digit(peek(scanner))) {
        advance(scanner);
    }
    return make_token(scanner, identifier_type(scanner));
}

static bool is_hex_digit(char c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* Consumes the rest of a run of digits whose first digit was just read. A
   single '_' may stand between two digits; returns false at any other '_'. */
static bool scan_digit_run(Scanner *scanner, bool (*digit)(char)) {
    for (;;) {
        if (digit(peek(scanner))) {
            advance(scanner);
        } else if (peek(scanner) == '_') {
            if (!digit(peek_next(scanner))) return false;
            advance(scanner);
        } else {
            return true;
        }
    }
}

static const char MISPLACED_SEPARATOR[] =
    "A '_' in a number must stand between two digits.";

/* A number literal: decimal digits with an optional fraction and exponent
   (12, 1.5, 6.02e23, 1e-9), or hexadecimal digits after 0x (0xFF). Its first
   digit has been read. The parser converts the text. */
static Token scan_number(Scanner *scanner) {
    if (scanner->start[0] == '0' && (peek(scanner) == 'x' || peek(scanner) == 'X')) {
        advance(scanner);
        if (!is_hex_digit(peek(scanner))) {
            return error_token(scanner, "Expected hex digits after '0x'.");
        }
        advance(scanner);
        if (!scan_digit_run(scanner, is_hex_digit)) {
            return error_token(scanner, MISPLACED_SEPARATOR);
        }
    } else {
        if (!scan_digit_run(scanner, is_digit)) {
            return error_token(scanner, MISPLACED_SEPARATOR);
        }
        /* A fraction, but not the range operator (..) */
        if (peek(scanner) == '.' && is_digit(peek_next(scanner))) {
            advance(scanner);
            advance(scanner);
            if (!scan_digit_run(scanner, is_digit)) {
                return error_token(scanner, MISPLACED_SEPARATOR);
            }
        }
        if (peek(scanner) == 'e' || peek(scanner) == 'E') {
            advance(scanner);
            if (peek(scanner) == '+' || peek(scanner) == '-') advance(scanner);
            if (!is_digit(peek(scanner))) {
                return error_token(scanner, "Expected digits after the 'e' in a number.");
            }
            advance(scanner);
            if (!scan_digit_run(scanner, is_digit)) {
                return error_token(scanner, MISPLACED_SEPARATOR);
            }
        }
    }

    if (is_alpha(peek(scanner))) {
        return error_token(scanner, "A number cannot be followed by a letter.");
    }
    return make_token(scanner, TOKEN_NUMBER);
}

static Token scan_string(Scanner *scanner) {
    while (peek(scanner) != '"' && !is_at_end(scanner)) {
        /* Skip an escape, but not the end of the source after a '\\'. */
        if (peek(scanner) == '\\' && peek_next(scanner) != '\0') advance(scanner);
        if (peek(scanner) == '\n') scanner->line++;
        advance(scanner);
    }

    if (is_at_end(scanner)) return error_token(scanner, "This string is never closed.");
    advance(scanner); /* closing quote */
    return make_token(scanner, TOKEN_STRING);
}

static Token scan_interp_string(Scanner *scanner) {
    /* The '_' has been consumed, now expect '"' */
    if (peek(scanner) != '"') return error_token(scanner, "Expected '\"' after '_'.");
    advance(scanner); /* consume opening '"' */

    int brace_depth = 0;
    bool expression_string = false;
    while (!is_at_end(scanner)) {
        char c = peek(scanner);
        if (c == '\\') {
            advance(scanner);
            if (!is_at_end(scanner)) {
                if (peek(scanner) == '\n') scanner->line++;
                advance(scanner);
            }
            continue;
        }
        if (c == '\n') scanner->line++;

        if (brace_depth == 0) {
            if (c == '"') break;
            if (c == '{') brace_depth = 1;
        } else if (c == '"') {
            expression_string = !expression_string;
        } else if (!expression_string && c == '{') {
            brace_depth++;
        } else if (!expression_string && c == '}') {
            brace_depth--;
        }
        advance(scanner);
    }

    if (is_at_end(scanner)) return error_token(scanner, "This string is never closed.");
    advance(scanner); /* closing quote */
    return make_token(scanner, TOKEN_INTERP_STRING);
}

/* Main scan function */

Token scan_token(Scanner *scanner) {
    if (!skip_whitespace(scanner)) return error_token(scanner, "This comment is never closed.");
    scanner->start = scanner->current;

    if (is_at_end(scanner)) return make_token(scanner, TOKEN_EOF);

    char c = advance(scanner);

    /* Identifiers and keywords */
    if (is_alpha(c)) {
        /* Check for interpolated string: _"..." */
        if (c == '_' && peek(scanner) == '"') {
            return scan_interp_string(scanner);
        }
        return scan_identifier(scanner);
    }

    /* Numbers */
    if (is_digit(c)) return scan_number(scanner);

    /* Punctuation */
    switch (c) {
        case '(': return make_token(scanner, TOKEN_LEFT_PAREN);
        case ')': return make_token(scanner, TOKEN_RIGHT_PAREN);
        case '{': return make_token(scanner, TOKEN_LEFT_BRACE);
        case '}': return make_token(scanner, TOKEN_RIGHT_BRACE);
        case '[': return make_token(scanner, TOKEN_LEFT_BRACKET);
        case ']': return make_token(scanner, TOKEN_RIGHT_BRACKET);
        case ';': return make_token(scanner, TOKEN_SEMICOLON);
        case ',': return make_token(scanner, TOKEN_COMMA);
        case '+':
            return make_token(scanner, match(scanner, '=') ? TOKEN_PLUS_EQUAL : TOKEN_PLUS);
        case '-':
            return make_token(scanner, match(scanner, '=') ? TOKEN_MINUS_EQUAL : TOKEN_MINUS);
        case '*':
            return make_token(scanner, match(scanner, '=') ? TOKEN_STAR_EQUAL : TOKEN_STAR);
        case '/':
            return make_token(scanner, match(scanner, '=') ? TOKEN_SLASH_EQUAL : TOKEN_SLASH);
        case '%':
            return make_token(scanner, match(scanner, '=') ? TOKEN_PERCENT_EQUAL : TOKEN_PERCENT);
        case ':': return make_token(scanner, TOKEN_COLON);
        case '@': return make_token(scanner, TOKEN_AT);
        case '&': return make_token(scanner, TOKEN_AMPERSAND);
        case '?': return make_token(scanner, TOKEN_QUESTION);
        case '.':
            if (match(scanner, '.')) {
                if (match(scanner, '=')) return make_token(scanner, TOKEN_DOT_DOT_EQUAL);
                return make_token(scanner, TOKEN_DOT_DOT);
            }
            return make_token(scanner, TOKEN_DOT);
        case '!':
            return make_token(scanner, match(scanner, '=') ? TOKEN_BANG_EQUAL : TOKEN_BANG);
        case '=':
            return make_token(scanner, match(scanner, '=') ? TOKEN_EQUAL_EQUAL : TOKEN_EQUAL);
        case '<':
            return make_token(scanner, match(scanner, '=') ? TOKEN_LESS_EQUAL : TOKEN_LESS);
        case '>':
            return make_token(scanner, match(scanner, '=') ? TOKEN_GREATER_EQUAL : TOKEN_GREATER);
        case '"':
            return scan_string(scanner);
    }

    return error_token(scanner, "Unexpected character.");
}

/* ========================================================================
 * Diagnostics
 *
 * Errors collect in a per-thread list from the outermost mg_diag_begin
 * until mg_diag_take hands them over. Each one copies the text of its
 * source line, since an imported module's source is freed before the
 * errors are printed.
 * ======================================================================== */

/* At most this many errors are kept from one compile. */
#define MG_DIAG_MAX 50
/* Source lines longer than this are cut when copied. */
#define MG_DIAG_MAX_LINE 400

static MG_THREAD_LOCAL MgDiagSource *diag_frame;
static MG_THREAD_LOCAL MgDiagnostic *diag_items;
static MG_THREAD_LOCAL int diag_count;
static MG_THREAD_LOCAL int diag_capacity;
static MG_THREAD_LOCAL int diag_last = -1;

static char *diag_vformat(const char *format, va_list args) {
    va_list copy;
    va_copy(copy, args);
    int needed = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (needed < 0) needed = 0;
    char *text = (char *)mg_xmalloc((size_t)needed + 1);
    vsnprintf(text, (size_t)needed + 1, format, args);
    return text;
}

static char *diag_strdup(const char *text) {
    if (!text) return NULL;
    size_t length = strlen(text);
    char *copy = (char *)mg_xmalloc(length + 1);
    memcpy(copy, text, length + 1);
    return copy;
}

void mg_diag_begin(MgDiagSource *frame, const char *text, const char *file) {
    text = skip_byte_order_mark(text);
    frame->text = text;
    frame->length = text ? strlen(text) : 0;
    frame->file = file ? file : "<script>";
    frame->outer = diag_frame;
    frame->line_start = NULL;
    frame->line_end = NULL;
    if (!diag_frame) {
        /* A new compile: drop anything an earlier one left behind. */
        mg_diag_free(diag_items, diag_count);
        diag_items = NULL;
        diag_count = 0;
        diag_capacity = 0;
    }
    diag_frame = frame;
    diag_last = -1;
}

void mg_diag_end(MgDiagSource *frame) {
    if (diag_frame == frame) diag_frame = frame->outer;
    diag_last = -1;
}

const MgDiagSource *mg_diag_innermost(void) {
    return diag_frame;
}

int mg_diag_count(void) {
    return diag_count;
}

static void diag_free_items(MgDiagnostic *diagnostics, int count) {
    for (int i = 0; i < count; i++) {
        MgDiagnostic *d = &diagnostics[i];
        free(d->file);
        free(d->message);
        free(d->label);
        free(d->hint);
        free(d->replacement);
        free(d->source_line);
        free(d->related_file);
        free(d->related_label);
        free(d->related_source_line);
    }
}

void mg_diag_forget(int count) {
    if (count >= diag_count) return;
    diag_free_items(diag_items + count, diag_count - count);
    diag_count = count;
    diag_last = -1;
}

MgDiagnostic *mg_diag_take(int *count) {
    MgDiagnostic *items = diag_items;
    *count = diag_count;
    diag_items = NULL;
    diag_count = 0;
    diag_capacity = 0;
    diag_last = -1;
    return items;
}

void mg_diag_free(MgDiagnostic *diagnostics, int count) {
    if (!diagnostics) return;
    diag_free_items(diagnostics, count);
    free(diagnostics);
}

void mg_diag_detach(void) {
    diag_last = -1;
}

void mg_diag_related_from(int index) {
    if (diag_last < 0 || index < 0 || index >= diag_count || index == diag_last) return;
    MgDiagnostic *d = &diag_items[diag_last];
    const MgDiagnostic *from = &diag_items[index];
    free(d->related_file);
    free(d->related_label);
    free(d->related_source_line);
    d->related_file = diag_strdup(from->file);
    d->related_line = from->line;
    d->related_column = from->column;
    d->related_length = from->length;
    d->related_label = diag_strdup(from->message);
    d->related_source_line = diag_strdup(from->source_line);
}

/* The frame whose text holds `at`, or NULL. */
static MgDiagSource *diag_frame_of(const char *at) {
    if (!at) return NULL;
    for (MgDiagSource *frame = diag_frame; frame; frame = frame->outer) {
        if (frame->text && at >= frame->text && at <= frame->text + frame->length) {
            return frame;
        }
    }
    return NULL;
}

int mg_diag_column(const char *at) {
    MgDiagSource *frame = diag_frame_of(at);
    if (!frame) return 0;
    /* Asked about every instruction, so a long line is not read each time. */
    if (!frame->line_start || at < frame->line_start || at > frame->line_end) {
        const char *start = at;
        const char *end = at;
        while (start > frame->text && start[-1] != '\n') start--;
        while (end < frame->text + frame->length && *end != '\n') end++;
        frame->line_start = start;
        frame->line_end = end;
    }
    return (int)(at - frame->line_start) + 1;
}

/* A copy of the line that starts at `line_start`, without its line break. */
static char *diag_copy_line(const char *line_start, const char *text_end) {
    const char *end = line_start;
    while (end < text_end && *end != '\n') end++;
    if (end > line_start && end[-1] == '\r') end--;
    size_t length = (size_t)(end - line_start);
    if (length > MG_DIAG_MAX_LINE) length = MG_DIAG_MAX_LINE;
    char *copy = (char *)mg_xmalloc(length + 1);
    memcpy(copy, line_start, length);
    copy[length] = '\0';
    return copy;
}

/* Finds where `at` is: its file, line, column and source line, with
   `*length` cut to the end of that line. Without `at`, the source line of
   `*line` in the innermost frame. */
static void diag_locate(const char *at, int *length, int *line, int *column,
                        char **file, char **source_line) {
    MgDiagSource *frame = diag_frame_of(at);
    *column = 0;
    *source_line = NULL;
    if (frame) {
        const char *text = frame->text;
        int found_line = 1;
        const char *line_start = text;
        for (const char *p = text; p < at; p++) {
            if (*p == '\n') {
                found_line++;
                line_start = p + 1;
            }
        }
        *line = found_line;
        *column = (int)(at - line_start) + 1;
        *file = diag_strdup(frame->file);
        *source_line = diag_copy_line(line_start, text + frame->length);
        int rest = (int)strlen(*source_line) - (*column - 1);
        if (rest < 0) rest = 0;
        if (*length > rest) *length = rest;
        if (*length < 0) *length = 0;
        return;
    }
    *length = 0;
    frame = diag_frame;
    *file = diag_strdup(frame ? frame->file : "<script>");
    if (!frame || !frame->text || *line <= 0) return;
    const char *p = frame->text;
    const char *end = frame->text + frame->length;
    for (int current = 1; current < *line && p < end; p++) {
        if (*p == '\n') current++;
    }
    if (p < end || (p == end && *line == 1)) {
        *source_line = diag_copy_line(p, end);
    }
}

void mg_diag_error(const char *at, int length, int line, const char *format, ...) {
    diag_last = -1;
    if (diag_count >= MG_DIAG_MAX) return;
    if (diag_count == diag_capacity) {
        diag_capacity = diag_capacity < 8 ? 8 : diag_capacity * 2;
        diag_items = (MgDiagnostic *)mg_xrealloc(diag_items,
                                                 sizeof(MgDiagnostic) * (size_t)diag_capacity);
    }
    MgDiagnostic *d = &diag_items[diag_count];
    memset(d, 0, sizeof(*d));
    va_list args;
    va_start(args, format);
    d->message = diag_vformat(format, args);
    va_end(args);
    d->line = line;
    d->length = length;
    diag_locate(at, &d->length, &d->line, &d->column, &d->file, &d->source_line);
    diag_last = diag_count++;
}

void mg_diag_label(const char *format, ...) {
    if (diag_last < 0) return;
    MgDiagnostic *d = &diag_items[diag_last];
    va_list args;
    va_start(args, format);
    free(d->label);
    d->label = diag_vformat(format, args);
    va_end(args);
}

void mg_diag_hint(const char *format, ...) {
    if (diag_last < 0) return;
    MgDiagnostic *d = &diag_items[diag_last];
    va_list args;
    va_start(args, format);
    free(d->hint);
    d->hint = diag_vformat(format, args);
    va_end(args);
}

void mg_diag_replacement(const char *text, int length, int wrong_length) {
    if (diag_last < 0 || diag_items[diag_last].length != wrong_length) return;
    MgDiagnostic *d = &diag_items[diag_last];
    free(d->replacement);
    d->replacement = (char *)mg_xmalloc((size_t)length + 1);
    memcpy(d->replacement, text, (size_t)length);
    d->replacement[length] = '\0';
}

void mg_diag_related(const char *at, int length, int line, const char *format, ...) {
    if (diag_last < 0) return;
    MgDiagnostic *d = &diag_items[diag_last];
    free(d->related_file);
    free(d->related_label);
    free(d->related_source_line);
    va_list args;
    va_start(args, format);
    d->related_label = diag_vformat(format, args);
    va_end(args);
    d->related_line = line;
    d->related_length = length;
    diag_locate(at, &d->related_length, &d->related_line, &d->related_column,
                &d->related_file, &d->related_source_line);
}

/* --- Files --- */

#ifdef _WIN32
wchar_t *mg_to_wide(const char *text) {
    UINT page = CP_UTF8;
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0);
    if (length <= 0) {
        page = CP_ACP;
        length = MultiByteToWideChar(CP_ACP, 0, text, -1, NULL, 0);
    }
    if (length <= 0) return NULL;
    wchar_t *wide = (wchar_t *)malloc(sizeof(wchar_t) * (size_t)length);
    if (wide) MultiByteToWideChar(page, 0, text, -1, wide, length);
    return wide;
}

char *mg_from_wide(const wchar_t *text) {
    int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
    if (length <= 0) return NULL;
    char *out = (char *)malloc((size_t)length);
    if (out) WideCharToMultiByte(CP_UTF8, 0, text, -1, out, length, NULL, NULL);
    return out;
}

FILE *mg_fopen(const char *path, const char *mode) {
    wchar_t *wide = mg_to_wide(path);
    wchar_t *wide_mode = mg_to_wide(mode);
    FILE *file = wide && wide_mode ? _wfopen(wide, wide_mode) : NULL;
    free(wide);
    free(wide_mode);
    return file;
}

void mg_list_directory(const char *path, MgDirectoryVisitor visit, void *userdata) {
    size_t length = strlen(path);
    char *pattern = (char *)mg_xmalloc(length + 3);
    memcpy(pattern, path, length);
    memcpy(pattern + length, "/*", 3);
    wchar_t *wide = mg_to_wide(pattern);
    free(pattern);
    if (!wide) return;
    WIN32_FIND_DATAW entry;
    HANDLE search = FindFirstFileW(wide, &entry);
    free(wide);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        char *name = mg_from_wide(entry.cFileName);
        if (name && strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
            visit(name, (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                        (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0, userdata);
        }
        free(name);
    } while (FindNextFileW(search, &entry));
    FindClose(search);
}

bool mg_file_exists(const char *path, bool regular_only) {
    wchar_t *wide = mg_to_wide(path);
    struct _stat64 info;
    bool found = wide && _wstat64(wide, &info) == 0 &&
                 (!regular_only || (info.st_mode & S_IFMT) == S_IFREG);
    free(wide);
    return found;
}

int mg_remove(const char *path) {
    wchar_t *wide = mg_to_wide(path);
    int result = wide ? _wremove(wide) : -1;
    free(wide);
    return result;
}

int mg_rename(const char *from, const char *to) {
    wchar_t *wide_from = mg_to_wide(from);
    wchar_t *wide_to = mg_to_wide(to);
    int result = wide_from && wide_to ? _wrename(wide_from, wide_to) : -1;
    free(wide_from);
    free(wide_to);
    return result;
}

/* Copies `text`, a heap string or NULL, to `out` and frees it. */
static bool take_path(char *text, char *out, size_t size) {
    bool fits = text && strlen(text) < size;
    if (fits) strcpy(out, text);
    free(text);
    return fits;
}

bool mg_getcwd(char *out, size_t size) {
    wchar_t *wide = _wgetcwd(NULL, 0);
    char *text = wide ? mg_from_wide(wide) : NULL;
    free(wide);
    return take_path(text, out, size);
}

void mg_full_path(char *path, size_t size) {
    wchar_t *wide = mg_to_wide(path);
    wchar_t *full = wide ? _wfullpath(NULL, wide, 0) : NULL;
    free(wide);
    if (!full) return;
    /* Windows ignores case in names, so look up how each one is written.
       The drive, or the server and its share, come first. */
    wchar_t *at = full;
    if (full[0] == L'\\' && full[1] == L'\\') {
        at = wcschr(full + 2, L'\\');
        if (at) at = wcschr(at + 1, L'\\');
    } else if (full[0] && full[1] == L':') {
        full[0] = towupper(full[0]);
        at = full + 2;
    }
    while (at && *at) {
        while (*at == L'\\') at++;
        wchar_t *end = at;
        while (*end && *end != L'\\') end++;
        if (end == at) break;
        wchar_t after = *end;
        *end = L'\0';
        WIN32_FIND_DATAW found;
        HANDLE search = FindFirstFileW(full, &found);
        if (search != INVALID_HANDLE_VALUE) {
            FindClose(search);
            /* Only the case may differ: the name can also be a short 8.3 one,
               or one like <stdin>, which Windows reads as a pattern. */
            if (CompareStringOrdinal(found.cFileName, -1, at, (int)(end - at), TRUE) ==
                CSTR_EQUAL) {
                memcpy(at, found.cFileName, sizeof(wchar_t) * (size_t)(end - at));
            }
        }
        *end = after;
        at = end;
    }
    char *text = mg_from_wide(full);
    free(full);
    take_path(text, path, size);
}
#else
FILE *mg_fopen(const char *path, const char *mode) {
    return fopen(path, mode);
}

void mg_list_directory(const char *path, MgDirectoryVisitor visit, void *userdata) {
    DIR *directory = opendir(path);
    if (!directory) return;
    for (struct dirent *entry = readdir(directory); entry; entry = readdir(directory)) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        size_t size = strlen(path) + strlen(entry->d_name) + 2;
        char *full = (char *)mg_xmalloc(size);
        snprintf(full, size, "%s/%s", path, entry->d_name);
        struct stat info;
        bool is_directory = lstat(full, &info) == 0 && S_ISDIR(info.st_mode);
        free(full);
        visit(entry->d_name, is_directory, userdata);
    }
    closedir(directory);
}

bool mg_file_exists(const char *path, bool regular_only) {
    struct stat info;
    return stat(path, &info) == 0 && (!regular_only || (info.st_mode & S_IFMT) == S_IFREG);
}

int mg_remove(const char *path) {
    return remove(path);
}

int mg_rename(const char *from, const char *to) {
    return rename(from, to);
}

bool mg_getcwd(char *out, size_t size) {
    return getcwd(out, size) != NULL;
}

void mg_full_path(char *path, size_t size) {
    char *full = realpath(path, NULL);
    if (full && strlen(full) < size) strcpy(path, full);
    free(full);
}
#endif

/* --- Printing --- */

const char *mg_display_path(const char *path) {
    if (!path) return "<script>";
    char cwd[4096];
    if (!mg_getcwd(cwd, sizeof(cwd))) return path;
    size_t length = strlen(cwd);
    while (length > 0 && (cwd[length - 1] == '/' || cwd[length - 1] == '\\')) length--;
    if (length == 0 || strlen(path) <= length + 1) return path;
    for (size_t i = 0; i < length; i++) {
        char a = path[i] == '\\' ? '/' : path[i];
        char b = cwd[i] == '\\' ? '/' : cwd[i];
#ifdef _WIN32
        a = (char)tolower((unsigned char)a);
        b = (char)tolower((unsigned char)b);
#endif
        if (a != b) return path;
    }
    if (path[length] != '/' && path[length] != '\\') return path;
    return path + length + 1;
}

#define DIAG_RESET "\x1b[0m"
#define DIAG_BOLD "\x1b[1m"
#define DIAG_RED "\x1b[1;31m"
#define DIAG_BLUE "\x1b[1;34m"
#define DIAG_CYAN "\x1b[1;36m"

static void diag_style(FILE *out, bool color, const char *style) {
    if (color) fputs(style, out);
}

/* The screen column where byte `column` of `text` starts, with tabs as four
   spaces and each UTF-8 character as one. */
static int diag_screen_column(const char *text, int column) {
    int screen = 0;
    for (int i = 0; i < column - 1 && text[i]; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\t') screen += 4;
        else if ((c & 0xC0) != 0x80) screen++;
    }
    return screen;
}

static int diag_screen_width(const char *text, int column, int length) {
    int start = diag_screen_column(text, column);
    int end = diag_screen_column(text, column + length);
    return end > start ? end - start : 1;
}

static void diag_gutter(FILE *out, bool color, int width, int line) {
    diag_style(out, color, DIAG_BLUE);
    if (line > 0) fprintf(out, "%*d |", width, line);
    else fprintf(out, "%*s |", width, "");
    diag_style(out, color, DIAG_RESET);
}

static void diag_source_row(FILE *out, bool color, int width, int line, const char *text) {
    diag_gutter(out, color, width, line);
    if (text[0]) fputc(' ', out);
    for (const char *p = text; *p; p++) {
        if (*p == '\t') fputs("    ", out);
        else fputc(*p, out);
    }
    fputc('\n', out);
}

static void diag_marker_row(FILE *out, bool color, int width, const char *text, int column,
                            int length, char mark, const char *label) {
    diag_gutter(out, color, width, 0);
    fprintf(out, " %*s", diag_screen_column(text, column), "");
    diag_style(out, color, mark == '^' ? DIAG_RED : DIAG_BLUE);
    int marks = diag_screen_width(text, column, length > 0 ? length : 1);
    for (int i = 0; i < marks; i++) fputc(mark, out);
    if (label && label[0]) fprintf(out, " %s", label);
    diag_style(out, color, DIAG_RESET);
    fputc('\n', out);
}

static int diag_digits(int n) {
    int digits = 1;
    while (n >= 10) {
        n /= 10;
        digits++;
    }
    return digits;
}

void mg_diag_print(FILE *out, const MgDiagnostic *d, const char *heading, bool color) {
    diag_style(out, color, DIAG_RED);
    fputs(heading ? heading : "error", out);
    diag_style(out, color, DIAG_RESET);
    diag_style(out, color, DIAG_BOLD);
    fprintf(out, ": %s", d->message ? d->message : "");
    diag_style(out, color, DIAG_RESET);
    fputc('\n', out);

    bool related_here = d->related_file && d->related_line > 0 && d->related_source_line &&
                        d->file && strcmp(d->related_file, d->file) == 0 && d->source_line;
    int widest = d->line;
    if (related_here && d->related_line > widest) widest = d->related_line;
    int width = diag_digits(widest > 0 ? widest : 1);

    diag_style(out, color, DIAG_BLUE);
    fprintf(out, "%*s--> ", width, "");
    diag_style(out, color, DIAG_RESET);
    const char *file = mg_display_path(d->file);
    if (d->line > 0 && d->column > 0) {
        fprintf(out, "%s:%d:%d\n", file, d->line, d->column);
    } else if (d->line > 0) {
        fprintf(out, "%s:%d\n", file, d->line);
    } else {
        fprintf(out, "%s\n", file);
    }

    if (d->source_line) {
        diag_gutter(out, color, width, 0);
        fputc('\n', out);
        /* The two places in line order, with "..." between distant lines. */
        bool related_first = related_here && d->related_line < d->line;
        if (related_first) {
            diag_source_row(out, color, width, d->related_line, d->related_source_line);
            if (d->related_column > 0) {
                diag_marker_row(out, color, width, d->related_source_line, d->related_column,
                                d->related_length, '-', d->related_label);
            }
            if (d->line - d->related_line > 1) {
                diag_style(out, color, DIAG_BLUE);
                fprintf(out, "%*s...\n", width, "");
                diag_style(out, color, DIAG_RESET);
            }
        }
        diag_source_row(out, color, width, d->line, d->source_line);
        /* Two places on one line: the one further left first. */
        if (related_here && d->related_line == d->line && d->related_column > 0 &&
            d->related_column < d->column) {
            diag_marker_row(out, color, width, d->source_line, d->related_column,
                            d->related_length, '-', d->related_label);
        }
        if (d->column > 0) {
            diag_marker_row(out, color, width, d->source_line, d->column, d->length, '^',
                            d->label);
        }
        if (related_here && d->related_line == d->line && d->related_column > 0 &&
            d->related_column >= d->column) {
            diag_marker_row(out, color, width, d->source_line, d->related_column,
                            d->related_length, '-', d->related_label);
        }
        if (related_here && d->related_line > d->line) {
            if (d->related_line - d->line > 1) {
                diag_style(out, color, DIAG_BLUE);
                fprintf(out, "%*s...\n", width, "");
                diag_style(out, color, DIAG_RESET);
            }
            diag_source_row(out, color, width, d->related_line, d->related_source_line);
            if (d->related_column > 0) {
                diag_marker_row(out, color, width, d->related_source_line, d->related_column,
                                d->related_length, '-', d->related_label);
            }
        }
    }

    if (d->related_file && d->related_line > 0 && !related_here && d->related_label) {
        fprintf(out, "%*s = ", width, "");
        diag_style(out, color, DIAG_BLUE);
        fputs("note", out);
        diag_style(out, color, DIAG_RESET);
        if (d->related_column > 0) {
            fprintf(out, ": %s:%d:%d: %s\n", mg_display_path(d->related_file), d->related_line,
                    d->related_column, d->related_label);
        } else {
            fprintf(out, ": %s:%d: %s\n", mg_display_path(d->related_file), d->related_line,
                    d->related_label);
        }
    }
    if (d->hint && d->hint[0]) {
        fprintf(out, "%*s = ", width, "");
        diag_style(out, color, DIAG_CYAN);
        fputs("hint", out);
        diag_style(out, color, DIAG_RESET);
        fprintf(out, ": %s\n", d->hint);
    }
}

/* --- Suggestions --- */

/* Names longer than this are never compared. */
#define MG_SUGGEST_MAX 48

void mg_suggest_begin(MgSuggestion *suggestion, const char *name, int length) {
    suggestion->name = name;
    suggestion->name_length = length;
    suggestion->best = NULL;
    suggestion->best_length = 0;
    /* Names of one or two letters only match in another case; longer ones
       allow one edit, two from 6 letters and three from 12. */
    suggestion->best_distance = length < 3 ? 1 : length < 6 ? 2 : length < 12 ? 3 : 4;
}

/* Edits (insert, delete, change, swap two neighbours) from a to b, where a
   change of case costs nothing. */
static int suggest_distance(const char *a, int a_length, const char *b, int b_length) {
    int rows[3][MG_SUGGEST_MAX + 1];
    int *before = rows[0], *previous = rows[1], *current = rows[2];
    for (int j = 0; j <= b_length; j++) previous[j] = j;
    for (int i = 1; i <= a_length; i++) {
        current[0] = i;
        for (int j = 1; j <= b_length; j++) {
            char ca = (char)tolower((unsigned char)a[i - 1]);
            char cb = (char)tolower((unsigned char)b[j - 1]);
            int cost = ca == cb ? 0 : 1;
            int best = previous[j] + 1;
            if (current[j - 1] + 1 < best) best = current[j - 1] + 1;
            if (previous[j - 1] + cost < best) best = previous[j - 1] + cost;
            if (i > 1 && j > 1 &&
                ca == (char)tolower((unsigned char)b[j - 2]) &&
                (char)tolower((unsigned char)a[i - 2]) == cb &&
                before[j - 2] + 1 < best) {
                best = before[j - 2] + 1;
            }
            current[j] = best;
        }
        int *spare = before;
        before = previous;
        previous = current;
        current = spare;
    }
    return previous[b_length];
}

void mg_suggest_offer(MgSuggestion *suggestion, const char *candidate, int length) {
    if (!candidate || length <= 0 || length > MG_SUGGEST_MAX ||
        suggestion->name_length > MG_SUGGEST_MAX) {
        return;
    }
    /* Hidden names such as __builtin_tostring are never suggested. */
    if (length >= 2 && candidate[0] == '_' && candidate[1] == '_') return;
    if (length == suggestion->name_length &&
        memcmp(candidate, suggestion->name, (size_t)length) == 0) {
        return;
    }
    int difference = length - suggestion->name_length;
    if (difference < 0) difference = -difference;
    if (difference >= suggestion->best_distance) return;
    int distance = suggest_distance(suggestion->name, suggestion->name_length,
                                    candidate, length);
    if (distance < suggestion->best_distance) {
        suggestion->best = candidate;
        suggestion->best_length = length;
        suggestion->best_distance = distance;
    }
}

/* How many characters of names a list shows before it only counts them. */
#define MG_NAMES_SHOWN 100

void mg_names_begin(MgNameList *list) {
    list->text[0] = '\0';
    list->used = 0;
    list->listed = 0;
    list->count = 0;
}

void mg_names_add(MgNameList *list, const char *name, int length) {
    if (!name || length <= 0) return;
    list->count++;
    /* After the first name that does not fit, the rest are only counted,
       so the names shown keep their order. */
    if (list->listed < list->count - 1) return;
    int separator = list->listed > 0 ? 2 : 0;
    if (list->used + separator + length > MG_NAMES_SHOWN) return;
    list->used += snprintf(list->text + list->used, sizeof(list->text) - (size_t)list->used,
                           "%s%.*s", separator ? ", " : "", length, name);
    list->listed++;
}

const char *mg_names_hint(const MgNameList *list, const char *singular, const char *plural,
                          char *out, size_t size) {
    if (!out || size == 0 || list->listed == 0) return NULL;
    if (list->count == 1) {
        snprintf(out, size, "Its only %s is %s.", singular, list->text);
    } else if (list->listed < list->count) {
        snprintf(out, size, "Its %s are %s and %d more.", plural, list->text,
                 list->count - list->listed);
    } else {
        snprintf(out, size, "Its %s are %s.", plural, list->text);
    }
    return out;
}
