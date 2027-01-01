/* Heap objects and their allocation: the slab allocator, strings (some of
 * them interned, with ropes for +), arrays, dicts, functions, closures,
 * upvalues, natives, structs, instances, errors, VM tasks and coroutines.
 * Also the value formatter behind print and tostring, and the hash table
 * used for globals, string interning and struct field indexes. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <errno.h>
#include <locale.h>
#include "magnesium.h"

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#endif

/* ========================================================================
 * Fatal errors and allocation that cannot fail
 * ======================================================================== */

static _Atomic(MgFatalErrorHandler) fatal_error_handler;

void mg_set_fatal_error_handler(MgFatalErrorHandler handler) {
    atomic_store(&fatal_error_handler, handler);
}

void mg_fatal(const char *message) {
    MgFatalErrorHandler handler = atomic_load(&fatal_error_handler);
    if (handler) handler(message);
    fprintf(stderr, "%s\n", message);
    exit(1);
}

void *mg_xmalloc(size_t size) {
    void *memory = malloc(size ? size : 1);
    if (!memory) mg_fatal("Out of memory.");
    return memory;
}

void *mg_xcalloc(size_t count, size_t size) {
    void *memory = calloc(count ? count : 1, size ? size : 1);
    if (!memory) mg_fatal("Out of memory.");
    return memory;
}

void *mg_xrealloc(void *pointer, size_t size) {
    void *memory = realloc(pointer, size ? size : 1);
    if (!memory) mg_fatal("Out of memory.");
    return memory;
}

static void print_string(ObjString *string);

/* The pieces of a string from left to right. A string built with += is one
   level deeper for every +=, so this keeps its own stack and does not
   recurse. */
typedef struct {
    ObjString **items;
    int count;
    int capacity;
    ObjString *first[32];
} PieceWalk;

static void pieces_push(PieceWalk *walk, ObjString *string) {
    if (walk->count == walk->capacity) {
        int capacity = walk->capacity * 2;
        ObjString **items = walk->items == walk->first ? NULL : walk->items;
        items = (ObjString **)mg_xrealloc(items, sizeof(ObjString *) * (size_t)capacity);
        if (walk->items == walk->first) memcpy(items, walk->first, sizeof(walk->first));
        walk->items = items;
        walk->capacity = capacity;
    }
    walk->items[walk->count++] = string;
}

static void pieces_begin(PieceWalk *walk, ObjString *string) {
    walk->items = walk->first;
    walk->capacity = (int)(sizeof(walk->first) / sizeof(walk->first[0]));
    walk->count = 0;
    pieces_push(walk, string);
}

/* The next piece that has text, or NULL at the end. */
static ObjString *pieces_next(PieceWalk *walk) {
    while (walk->count > 0) {
        ObjString *string = walk->items[--walk->count];
        if (!string->is_rope) {
            if (string->length > 0) return string;
            continue;
        }
        pieces_push(walk, string->right);
        pieces_push(walk, string->left);
    }
    return NULL;
}

static void pieces_end(PieceWalk *walk) {
    if (walk->items != walk->first) free(walk->items);
}

static void copy_string_bytes(ObjString *string, char *dest) {
    PieceWalk walk;
    pieces_begin(&walk, string);
    for (ObjString *piece; (piece = pieces_next(&walk));) {
        memcpy(dest, piece->chars, (size_t)piece->length);
        dest += piece->length;
    }
    pieces_end(&walk);
}

/* strtod and snprintf use the decimal separator of the current C locale,
   which a host program may have changed with setlocale (to "," for many
   languages). Magnesium always uses '.', so '.' is swapped for the locale's
   separator on the way into strtod and back on the way out of snprintf. */
static const char *locale_decimal_point(void) {
    const char *point = localeconv()->decimal_point;
    return point && point[0] ? point : ".";
}

/* strtod for number text that is already known to be valid and uses '.'.
   Sets *range_error when the value is out of range (strtod's ERANGE). */
static double strtod_with_dot(const char *text, size_t length, bool *range_error) {
    const char *point = locale_decimal_point();
    size_t point_length = strlen(point);
    char small[128];
    size_t needed = length + point_length + 1;
    char *buffer = needed <= sizeof(small) ? small : (char *)mg_xmalloc(needed);
    size_t used = 0;
    for (size_t i = 0; i < length; i++) {
        if (text[i] == '.') {
            memcpy(buffer + used, point, point_length);
            used += point_length;
        } else if (text[i] != '_') {
            buffer[used++] = text[i];
        }
    }
    buffer[used] = '\0';
    errno = 0;
    double value = strtod(buffer, NULL);
    if (range_error) *range_error = errno == ERANGE;
    if (buffer != small) free(buffer);
    return value;
}

double mg_decimal_to_double(const char *text, size_t length) {
    return strtod_with_dot(text, length, NULL);
}

static bool is_c_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

static bool is_c_digit(char c) {
    return c >= '0' && c <= '9';
}

static bool equals_ignoring_case(const char *text, size_t length, const char *word) {
    for (size_t i = 0; i < length; i++) {
        char c = text[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != word[i] || word[i] == '\0') return false;
    }
    return word[length] == '\0';
}

bool mg_text_to_number(const char *text, size_t length, double *out) {
    size_t start = 0;
    size_t end = length;
    while (start < end && is_c_space(text[start])) start++;
    while (end > start && is_c_space(text[end - 1])) end--;

    size_t i = start;
    bool negative = false;
    if (i < end && (text[i] == '+' || text[i] == '-')) {
        negative = text[i] == '-';
        i++;
    }
    if (equals_ignoring_case(text + i, end - i, "inf")) {
        *out = negative ? -INFINITY : INFINITY;
        return true;
    }
    if (equals_ignoring_case(text + i, end - i, "nan")) {
        *out = NAN;
        return true;
    }

    size_t digits = 0;
    while (i < end && is_c_digit(text[i])) { i++; digits++; }
    if (i < end && text[i] == '.') {
        i++;
        while (i < end && is_c_digit(text[i])) { i++; digits++; }
    }
    if (digits == 0) return false;
    if (i < end && (text[i] == 'e' || text[i] == 'E')) {
        i++;
        if (i < end && (text[i] == '+' || text[i] == '-')) i++;
        size_t exponent_digits = 0;
        while (i < end && is_c_digit(text[i])) { i++; exponent_digits++; }
        if (exponent_digits == 0) return false;
    }
    if (i != end) return false;

    bool range_error = false;
    double value = strtod_with_dot(text + start, end - start, &range_error);
    if (range_error) return false;
    *out = value;
    return true;
}

/* Replaces the locale's decimal separator that snprintf wrote with '.'. */
static int with_decimal_dot(char *buffer, int length) {
    const char *point = locale_decimal_point();
    if (point[0] == '.' && point[1] == '\0') return length;
    char *at = strstr(buffer, point);
    if (!at) return length;
    size_t point_length = strlen(point);
    *at = '.';
    memmove(at + 1, at + point_length, strlen(at + point_length) + 1);
    return length - (int)(point_length - 1);
}

/* Writes the digits of `value`, with a '.' before the last `places` of them. */
static int write_digits(char *out, bool negative, uint64_t value, int places) {
    char digits[24];
    int count = 0;
    /* Dividing 32 bits is faster, and most numbers have no more. */
    while (value > UINT32_MAX) {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    }
    uint32_t low = (uint32_t)value;
    do {
        digits[count++] = (char)('0' + low % 10);
        low /= 10;
    } while (low != 0);
    while (count <= places) digits[count++] = '0';
    int length = 0;
    if (negative) out[length++] = '-';
    while (count > 0) {
        if (count == places) out[length++] = '.';
        out[length++] = digits[--count];
    }
    out[length] = '\0';
    return length;
}

/* Writes a fraction that has at most 15 digits, such as 0.1 or 12.25, and
   returns its length, or 0 for any other number. Such a fraction is a whole
   number divided by a power of ten. Both are exact, so when their quotient is
   `number`, reading the text back gives `number` too. */
static int write_short_fraction(char *out, double number) {
    static const double powers[] = {
        1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,
        1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19
    };
    double size = fabs(number);
    if (size < 1e-4) return 0;
    for (int places = 1; places <= 19; places++) {
        double scaled = size * powers[places];
        if (scaled >= 1e15) return 0;
        double whole = floor(scaled + 0.5);
        if (whole / powers[places] == size) {
            return write_digits(out, number < 0, (uint64_t)whole, places);
        }
    }
    return 0;
}

int format_number(char *buffer, size_t capacity, double number) {
    if (!buffer || capacity == 0) return -1;
    char text[32];
    char *out = capacity >= sizeof(text) ? buffer : text;
    int written = 0;
    /* 0 and -0 are equal, so they print the same. */
    if (number >= -9007199254740991.0 && number <= 9007199254740991.0) {
        int64_t whole = (int64_t)number;
        written = (double)whole == number
            ? write_digits(out, whole < 0, (uint64_t)(whole < 0 ? -whole : whole), 0)
            : write_short_fraction(out, number);
    }
    if (written > 0) {
        return out == buffer ? written : snprintf(buffer, capacity, "%s", text);
    }
    /* Spelled out, since C runtimes print NaN differently (Windows prints
       0 / 0 as "-nan(ind)"). */
    if (isnan(number)) return snprintf(buffer, capacity, "nan");
    if (isinf(number)) return snprintf(buffer, capacity, number < 0 ? "-inf" : "inf");

    /* The shortest text that reads back as the same number has at most 17
       digits. %g drops zeros at the end, so 15 digits also find anything
       shorter, except for numbers so close to 0 that they have fewer bits. */
    for (int precision = fabs(number) < DBL_MIN ? 1 : 15; precision <= 17; precision++) {
        int length = snprintf(buffer, capacity, "%.*g", precision, number);
        if (length < 0 || (size_t)length >= capacity) return length;
        char *end = NULL;
        double parsed = strtod(buffer, &end);
        if (end && *end == '\0' && parsed == number) return with_decimal_dot(buffer, length);
    }
    int length = snprintf(buffer, capacity, "%.17g", number);
    if (length < 0 || (size_t)length >= capacity) return length;
    return with_decimal_dot(buffer, length);
}

/* ========================================================================
 * Value formatting
 *
 * print, tostring, string interpolation and err.report all format values
 * here. A string on its own is written as-is. Inside an array, dict or
 * instance it is quoted and escaped, so collections read like Magnesium
 * source: [1, "a"], &< name = "Ada" >, Point { x = 1, y = 2 }.
 * ======================================================================== */

/* Containers nested deeper than this print as "...". */
#define FORMAT_MAX_DEPTH 32

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    /* Containers currently being formatted, so a self-reference prints as
       [...] instead of recursing forever. */
    Obj *open[FORMAT_MAX_DEPTH];
    int depth;
} Formatter;

static void format_value_into(Formatter *f, Value value, bool nested);

static void fmt_append(Formatter *f, const char *bytes, size_t length) {
    if (length == 0) return;
    if (length > f->capacity - f->length) {
        size_t capacity = f->capacity < 64 ? 64 : f->capacity;
        while (length > capacity - f->length) {
            if (capacity > SIZE_MAX / 2) {
                mg_fatal("Out of memory formatting value.");
            }
            capacity *= 2;
        }
        char *data = (char *)realloc(f->data, capacity);
        if (!data) {
            mg_fatal("Out of memory formatting value.");
        }
        f->data = data;
        f->capacity = capacity;
    }
    memcpy(f->data + f->length, bytes, length);
    f->length += length;
}

static void fmt_text(Formatter *f, const char *text) {
    fmt_append(f, text, strlen(text));
}

/* Writes bytes with the escapes a string literal accepts. */
static void fmt_escaped(Formatter *f, const char *chars, int length) {
    int start = 0;
    for (int i = 0; i < length; i++) {
        const char *escape;
        switch (chars[i]) {
            case '\\': escape = "\\\\"; break;
            case '"':  escape = "\\\""; break;
            case '\n': escape = "\\n"; break;
            case '\t': escape = "\\t"; break;
            case '\r': escape = "\\r"; break;
            case '\0': escape = "\\0"; break;
            default: continue;
        }
        fmt_append(f, chars + start, (size_t)(i - start));
        fmt_append(f, escape, 2);
        start = i + 1;
    }
    fmt_append(f, chars + start, (size_t)(length - start));
}

static void fmt_string(Formatter *f, ObjString *string, bool escaped) {
    PieceWalk walk;
    pieces_begin(&walk, string);
    for (ObjString *piece; (piece = pieces_next(&walk));) {
        if (escaped) fmt_escaped(f, piece->chars, piece->length);
        else fmt_append(f, piece->chars, (size_t)piece->length);
    }
    pieces_end(&walk);
}

static void fmt_quoted(Formatter *f, ObjString *string) {
    fmt_append(f, "\"", 1);
    fmt_string(f, string, true);
    fmt_append(f, "\"", 1);
}

/* A dict key prints bare when it lexes as one identifier, so the output
   is still valid dict literal syntax; anything else is quoted. */
static bool is_bare_key(ObjString *key) {
    int length = key->length;
    if (length == 0) return false;
    char small[64];
    char *text = length < (int)sizeof(small) ? small : (char *)malloc((size_t)length + 1);
    if (!text) {
        mg_fatal("Out of memory formatting value.");
    }
    copy_string_bytes(key, text);
    bool bare = true;
    for (int i = 0; i < length && bare; i++) {
        char c = text[i];
        bare = c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (i > 0 && c >= '0' && c <= '9');
    }
    if (bare) {
        text[length] = '\0';
        Scanner scanner;
        scanner_init(&scanner, text);
        Token token = scan_token(&scanner);
        bare = token.type == TOKEN_IDENTIFIER && token.length == length;
    }
    if (text != small) free(text);
    return bare;
}

static void fmt_function_name(Formatter *f, ObjFunction *fn) {
    if (!fn->name) {
        fmt_text(f, "<fn>");
    } else if (fn->name == fn->source_name) {
        /* The top-level script function is named after its source. */
        fmt_text(f, "<script>");
    } else {
        fmt_text(f, "<fn ");
        fmt_string(f, fn->name, false);
        fmt_text(f, ">");
    }
}

/* The same text as err.report: kind and message, then where the error was
   made and the hint when there is one. */
static void fmt_error_report(Formatter *f, ObjError *err) {
    fmt_text(f, "error[");
    if (err->kind) fmt_string(f, err->kind, false);
    else fmt_text(f, "Error");
    fmt_text(f, "]: ");
    if (err->message) fmt_string(f, err->message, false);
    if (err->file && err->line > 0) {
        char line[16];
        fmt_text(f, "\n  at ");
        fmt_string(f, err->file, false);
        snprintf(line, sizeof(line), ":%d", err->line);
        fmt_text(f, line);
        if (err->function) {
            fmt_text(f, " in ");
            fmt_string(f, err->function, false);
        }
    }
    if (err->hint && err->hint->length > 0) {
        fmt_text(f, "\n  hint: ");
        fmt_string(f, err->hint, false);
    }
}

/* Opens a container. Returns false, after writing a placeholder, when the
   container is already being formatted or the nesting is too deep. */
static bool fmt_open(Formatter *f, Obj *container, const char *cycle_text) {
    for (int i = 0; i < f->depth; i++) {
        if (f->open[i] == container) {
            fmt_text(f, cycle_text);
            return false;
        }
    }
    if (f->depth == FORMAT_MAX_DEPTH) {
        fmt_text(f, "...");
        return false;
    }
    f->open[f->depth++] = container;
    return true;
}

static void fmt_array(Formatter *f, ObjArray *array) {
    if (!fmt_open(f, (Obj *)array, "[...]")) return;
    fmt_append(f, "[", 1);
    for (int i = 0; i < array->count; i++) {
        if (i > 0) fmt_append(f, ", ", 2);
        format_value_into(f, array->items[i], true);
    }
    fmt_append(f, "]", 1);
    f->depth--;
}

static void fmt_dict(Formatter *f, ObjDict *dict) {
    if (!fmt_open(f, (Obj *)dict, "&<...>")) return;
    if (dict->count == 0) {
        fmt_text(f, "&<>");
        f->depth--;
        return;
    }
    fmt_text(f, "&< ");
    bool first = true;
    for (int i = 0; i < dict->entry_count; i++) {
        DictEntry *entry = &dict->entries[i];
        if (entry->key == DICT_DELETED_KEY) continue;
        if (!first) fmt_append(f, ", ", 2);
        first = false;
        if (!IS_STRING(entry->key)) format_value_into(f, entry->key, true);
        else if (is_bare_key(AS_STRING(entry->key))) fmt_string(f, AS_STRING(entry->key), false);
        else fmt_quoted(f, AS_STRING(entry->key));
        fmt_text(f, " = ");
        format_value_into(f, entry->value, true);
    }
    fmt_text(f, " >");
    f->depth--;
}

static void fmt_instance(Formatter *f, ObjInstance *instance) {
    ObjStruct *klass = instance->klass;
    fmt_string(f, klass->name, false);
    if (!fmt_open(f, (Obj *)instance, " {...}")) return;
    if (klass->field_count == 0) {
        fmt_text(f, " {}");
        f->depth--;
        return;
    }
    fmt_text(f, " { ");
    for (int i = 0; i < klass->field_count; i++) {
        if (i > 0) fmt_append(f, ", ", 2);
        fmt_string(f, klass->field_names[i], false);
        fmt_text(f, " = ");
        format_value_into(f, instance->fields[i], true);
    }
    fmt_text(f, " }");
    f->depth--;
}

/* Formats null, booleans and numbers. Returns the length written. */
static int format_scalar(char *buffer, size_t capacity, Value value) {
    if (IS_NULL(value)) return snprintf(buffer, capacity, "null");
    if (IS_BOOL(value)) return snprintf(buffer, capacity, "%s", AS_BOOL(value) ? "true" : "false");
    if (IS_INT(value)) return snprintf(buffer, capacity, "%d", AS_INT(value));
    return format_number(buffer, capacity, AS_NUMBER(value));
}

static void format_value_into(Formatter *f, Value value, bool nested) {
    if (!IS_OBJ(value)) {
        char buffer[64];
        int length = format_scalar(buffer, sizeof(buffer), value);
        if (length > 0 && (size_t)length < sizeof(buffer)) {
            fmt_append(f, buffer, (size_t)length);
        }
    } else {
        Obj *obj = AS_OBJ(value);
        switch (obj->type) {
            case OBJ_STRING:
                if (nested) fmt_quoted(f, AS_STRING(value));
                else fmt_string(f, AS_STRING(value), false);
                break;
            case OBJ_ARRAY:
                fmt_array(f, AS_ARRAY(value));
                break;
            case OBJ_DICT:
                fmt_dict(f, AS_DICT(value));
                break;
            case OBJ_INSTANCE:
                fmt_instance(f, AS_INSTANCE(value));
                break;
            case OBJ_FUNCTION:
                fmt_function_name(f, AS_FUNCTION(value));
                break;
            case OBJ_CLOSURE:
                fmt_function_name(f, AS_CLOSURE(value)->function);
                break;
            case OBJ_NATIVE:
                fmt_text(f, "<native ");
                fmt_string(f, AS_NATIVE(value)->name, false);
                fmt_text(f, ">");
                break;
            case OBJ_FFI:
                fmt_text(f, "<ffi ");
                fmt_string(f, AS_FFI(value)->name, false);
                fmt_text(f, ">");
                break;
            case OBJ_NATIVE_HANDLE:
                fmt_text(f, "<native-handle ");
                fmt_string(f, AS_NATIVE_HANDLE(value)->type_name, false);
                fmt_text(f, ">");
                break;
            case OBJ_STRUCT:
                fmt_text(f, "<struct ");
                fmt_string(f, AS_STRUCT_OBJ(value)->name, false);
                fmt_text(f, ">");
                break;
            case OBJ_ERROR:
                if (nested) {
                    ObjError *err = AS_ERROR(value);
                    fmt_text(f, "error[");
                    if (err->kind) fmt_string(f, err->kind, false);
                    else fmt_text(f, "Error");
                    fmt_text(f, "]: ");
                    if (err->message) fmt_string(f, err->message, false);
                } else {
                    fmt_error_report(f, AS_ERROR(value));
                }
                break;
            case OBJ_VM_TASK:
                fmt_text(f, "<vm-task>");
                break;
            case OBJ_COROUTINE:
                fmt_text(f, "<coroutine>");
                break;
            case OBJ_UPVALUE:
                fmt_text(f, "<upvalue>");
                break;
        }
    }
}

char *format_value(Value value, size_t *out_length) {
    Formatter f = {0};
    format_value_into(&f, value, false);
    fmt_append(&f, "", 1); /* terminator, so the result can back an ObjString */
    char *text = (char *)realloc(f.data, f.length);
    if (!text) text = f.data;
    *out_length = f.length - 1;
    return text;
}

void print_value(Value value) {
    if (IS_STRING(value)) {
        print_string(AS_STRING(value));
        return;
    }
    if (!IS_OBJ(value)) {
        char buffer[64];
        int length = format_scalar(buffer, sizeof(buffer), value);
        if (length > 0 && (size_t)length < sizeof(buffer)) {
            fwrite(buffer, 1, (size_t)length, stdout);
        }
        return;
    }
    size_t length;
    char *text = format_value(value, &length);
    fwrite(text, 1, length, stdout);
    free(text);
}

static void print_string(ObjString *string) {
    if (!string) return;
    PieceWalk walk;
    pieces_begin(&walk, string);
    for (ObjString *piece; (piece = pieces_next(&walk));) {
        fwrite(piece->chars, sizeof(char), (size_t)piece->length, stdout);
    }
    pieces_end(&walk);
}

const char *string_chars(VM *vm, ObjString *string) {
    if (!string->is_rope) return string->chars;

    char *chars = (char *)malloc((size_t)string->length + 1);
    if (!chars) {
        mg_fatal("Out of memory flattening string.");
    }

    copy_string_bytes(string, chars);
    chars[string->length] = '\0';

    string->chars = chars;
    string->capacity = string->length;
    string->is_rope = false;
    vm_track_allocation(vm, (size_t)string->length + 1);
    return string->chars;
}

char string_char_at(ObjString *string, int index) {
    while (string->is_rope) {
        if (index < string->left->length) {
            string = string->left;
        } else {
            index -= string->left->length;
            string = string->right;
        }
    }
    return string->chars[index];
}

/* How many pieces string_byte_at() steps through before it joins them. */
#define MAX_PIECE_STEPS 16

const char *string_byte_at(VM *vm, ObjString *string, int index) {
    ObjString *piece = string;
    int at = index;
    for (int steps = 0; piece->is_rope; steps++) {
        if (steps == MAX_PIECE_STEPS) return string_chars(vm, string) + index;
        if (at < piece->left->length) {
            piece = piece->left;
        } else {
            at -= piece->left->length;
            piece = piece->right;
        }
    }
    return piece->chars + at;
}

bool values_equal(Value a, Value b) {
    if (a == b) return !IS_NAN_NUMBER(a);
    if (IS_NUMERIC(a) && IS_NUMERIC(b)) return AS_NUMBER(a) == AS_NUMBER(b);
    return IS_STRING(a) && IS_STRING(b) && strings_equal(AS_STRING(a), AS_STRING(b));
}

/* ========================================================================
 * Slab allocator for small heap objects
 * ======================================================================== */
static const size_t SLAB_CLASS_SIZES[SLAB_CLASS_COUNT] = {
    16, 24, 32, 40, 48, 56, 64, 80, 96, 128, 192, 256, 384, 512, 768, 1024
};

size_t slab_slot_size(int class_index) {
    return SLAB_CLASS_SIZES[class_index];
}

size_t object_size(const Obj *object) {
    if (object->size_class != 0) return SLAB_CLASS_SIZES[object->size_class - 1];
    return ((const LargeObject *)object)[-1].size;
}

/* The smallest class with room for `size` bytes, up to MAX_SLAB_SIZE. */
static int size_class_for_size(size_t size) {
    if (size <= 64) return size <= 16 ? 0 : (int)((size + 7) / 8) - 2;
    int class_index = 7;
    while (SLAB_CLASS_SIZES[class_index] < size) class_index++;
    return class_index;
}

static MG_NOINLINE void slab_refill(VM *vm, int class_index) {
    size_t slot_size = SLAB_CLASS_SIZES[class_index];
    Slab *slab = (Slab *)mg_xmalloc(sizeof(Slab));
    slab->memory = (uint8_t *)mg_xmalloc(SLAB_SIZE);
    slab->class_index = class_index;
    slab->next = vm->slab_blocks;
    vm->slab_blocks = slab;

    /* The list goes up through the slab, the order memory is read best in. */
    FreeSlot *next = vm->slab_free_lists[class_index];
    for (size_t i = SLAB_SIZE / slot_size; i > 0; i--) {
        FreeSlot *slot = (FreeSlot *)(slab->memory + (i - 1) * slot_size);
        slot->obj.size_class = 0;
        slot->next = next;
        next = slot;
    }
    vm->slab_free_lists[class_index] = next;
}

static MG_NOINLINE Obj *allocate_large(VM *vm, size_t size) {
    LargeObject *large = (LargeObject *)malloc(sizeof(LargeObject) + size);
    if (!large) mg_fatal("Out of memory.");
    large->size = size;
    large->previous = NULL;
    large->next = vm->large_objects;
    if (large->next) large->next->previous = large;
    vm->large_objects = large;
    return (Obj *)(large + 1);
}

static MG_NOINLINE void grow_young(VM *vm) {
    vm->young_capacity = vm->young_capacity < 256 ? 256 : vm->young_capacity * 2;
    vm->young = (Obj **)mg_xrealloc(vm->young, sizeof(Obj *) * (size_t)vm->young_capacity);
}

Obj *allocate_object(VM *vm, size_t size, ObjType type) {
    const size_t nursery_limit = vm->nursery_limit;
    bool needs_major = size > vm->next_gc ||
                       vm->bytes_allocated > vm->next_gc - size;
    bool needs_minor = size > nursery_limit ||
                       vm->young_bytes > nursery_limit - size;
    /* Past the memory limit, collect everything first. If the request still
       does not fit, a MemoryError is reported, but the memory is handed out
       anyway so the caller can finish; the VM stops at its next check. */
    bool over_limit = __builtin_expect(vm->memory_limit != 0, 0) &&
                      (vm->memory_limit_crossed || size > vm->memory_limit ||
                       vm->bytes_allocated > vm->memory_limit - size);
    if (over_limit && !vm->memory_limit_reported) needs_major = true;

    /*
     * A major collection already collects both generations. Running a minor
     * first would age unrooted newborns held by in-progress C constructors,
     * then let the immediately following major collection sweep them. For
     * the same reason the memory limit never adds a second collection here.
     */
    if (needs_major) {
        gc_major_collect(vm);
    } else if (needs_minor) {
        gc_minor_collect(vm);
    }
    if (over_limit) gc_memory_limit_reached(vm, size);

    Obj *obj;
    size_t taken = size;
    if (__builtin_expect(size <= MAX_SLAB_SIZE, 1)) {
        int class_index = size_class_for_size(size);
        FreeSlot *slot = vm->slab_free_lists[class_index];
        if (__builtin_expect(slot == NULL, 0)) {
            slab_refill(vm, class_index);
            slot = vm->slab_free_lists[class_index];
        }
        vm->slab_free_lists[class_index] = slot->next;
        obj = &slot->obj;
        obj->size_class = (uint8_t)(class_index + 1);
        taken = SLAB_CLASS_SIZES[class_index];
    } else {
        obj = allocate_large(vm, size);
        obj->size_class = 0;
    }

    obj->type = type;
    obj->is_marked = false;
    obj->is_old = false;
    obj->gc_age = 0;
    if (__builtin_expect(vm->young_count == vm->young_capacity, 0)) grow_young(vm);
    vm->young[vm->young_count++] = obj;
    vm->bytes_allocated += taken;
    vm->young_bytes += size;
    return obj;
}

/* ========================================================================
 * Strings
 *
 * copy_string and take_string intern: they keep one ObjString for each text
 * in the VM's string table. new_text, take_text and concat_strings do not.
 * ======================================================================== */
static uint32_t hash_bytes_continue(uint32_t hash, const char *key, int length) {
    for (int i = 0; i < length; i++) {
        hash ^= (uint8_t)key[i];
        hash *= 16777619;
    }
    return hash;
}

static uint32_t hash_string(const char *key, int length) {
    return hash_bytes_continue(2166136261u, key, length);
}

/* Whether a string is the result of one +, like most joined strings. */
static bool has_two_pieces(const ObjString *string) {
    return string->is_rope && !string->left->is_rope && !string->right->is_rope;
}

/* The hash of a text continues from the hash of its beginning, so looking up a
   string after each += reads only what was added to it. */
uint32_t string_compute_hash(ObjString *string) {
    uint32_t hash;
    if (!string->is_rope) {
        hash = hash_string(string->chars, string->length);
    } else if (has_two_pieces(string)) {
        ObjString *right = string->right;
        hash = hash_bytes_continue(string_hash(string->left), right->chars, right->length);
    } else {
        PieceWalk walk;
        pieces_begin(&walk, string->right);
        ObjString *start = string->left;
        while (start->is_rope && start->hash == 0) {
            pieces_push(&walk, start->right);
            start = start->left;
        }
        hash = string_hash(start);
        for (ObjString *piece; (piece = pieces_next(&walk));) {
            hash = hash_bytes_continue(hash, piece->chars, piece->length);
        }
        pieces_end(&walk);
    }
    string->hash = hash;
    return hash;
}

/* A string's hash for a comparison, or 0. A joined string gets one when it is
   compared a second time: comparing it once reads it once, and comparing it
   with many others tells them apart without reading it again. Its capacity,
   which has no other use until the pieces are joined, marks the first time. */
static uint32_t hash_to_compare(ObjString *string) {
    if (string->hash == 0 && string->is_rope) {
        if (string->capacity != 0) return string_compute_hash(string);
        string->capacity = 1;
    }
    return string->hash;
}

bool strings_equal(ObjString *a, ObjString *b) {
    if (a == b) return true;
    if (a->length != b->length) return false;
    uint32_t hash_a = hash_to_compare(a);
    uint32_t hash_b = hash_to_compare(b);
    if (hash_a != 0 && hash_b != 0 && hash_a != hash_b) return false;
    if (a->is_rope && !b->is_rope) {
        ObjString *flat = b;
        b = a;
        a = flat;
    }
    if (!a->is_rope) {
        if (!b->is_rope) return memcmp(a->chars, b->chars, (size_t)a->length) == 0;
        if (has_two_pieces(b)) {
            size_t first = (size_t)b->left->length;
            return memcmp(a->chars, b->left->chars, first) == 0 &&
                   memcmp(a->chars + first, b->right->chars, (size_t)b->right->length) == 0;
        }
    }
    /* Compares run by run: up to the end of whichever piece ends first. */
    PieceWalk walk_a;
    PieceWalk walk_b;
    pieces_begin(&walk_a, a);
    pieces_begin(&walk_b, b);
    ObjString *piece_a = pieces_next(&walk_a);
    ObjString *piece_b = pieces_next(&walk_b);
    int at_a = 0;
    int at_b = 0;
    bool equal = true;
    while (piece_a && piece_b) {
        int left_a = piece_a->length - at_a;
        int left_b = piece_b->length - at_b;
        int run = left_a < left_b ? left_a : left_b;
        if (memcmp(piece_a->chars + at_a, piece_b->chars + at_b, (size_t)run) != 0) {
            equal = false;
            break;
        }
        at_a += run;
        at_b += run;
        if (at_a == piece_a->length) {
            piece_a = pieces_next(&walk_a);
            at_a = 0;
        }
        if (at_b == piece_b->length) {
            piece_b = pieces_next(&walk_b);
            at_b = 0;
        }
    }
    pieces_end(&walk_a);
    pieces_end(&walk_b);
    return equal;
}

/* Text up to this long is kept inside its ObjString, in one allocation. */
#define MAX_INLINE_TEXT 127

/* A string that is not a rope. `chars` is a NUL-terminated heap block it takes
   over. */
static ObjString *heap_string(VM *vm, char *chars, int length, uint32_t hash) {
    ObjString *string = (ObjString *)allocate_object(vm, sizeof(ObjString), OBJ_STRING);
    string->length = length;
    string->capacity = length;
    string->hash = hash;
    string->is_rope = false;
    string->is_interned = false;
    string->global_slot = 0;
    string->chars = chars;
    vm_track_allocation(vm, (size_t)length + 1);
    return string;
}

/* The same with up to MAX_INLINE_TEXT bytes of text, which are copied after the
   allocation, so they must not belong to an object. */
static ObjString *inline_string(VM *vm, const char *text, int length, uint32_t hash) {
    ObjString *string = (ObjString *)allocate_object(
        vm, offsetof(ObjString, right) + (size_t)length + 1, OBJ_STRING);
    string->length = length;
    string->capacity = length;
    string->hash = hash;
    string->is_rope = false;
    string->is_interned = false;
    string->global_slot = 0;
    char *own = string_inline_text(string);
    memcpy(own, text, (size_t)length);
    own[length] = '\0';
    string->chars = own;
    return string;
}

static ObjString *string_from(VM *vm, const char *chars, int length, uint32_t hash) {
    if (length > MAX_INLINE_TEXT) {
        char *copy = (char *)mg_xmalloc((size_t)length + 1);
        memcpy(copy, chars, (size_t)length);
        copy[length] = '\0';
        return heap_string(vm, copy, length, hash);
    }
    /* The allocation can free the object that `chars` belongs to. */
    char text[MAX_INLINE_TEXT + 1];
    memcpy(text, chars, (size_t)length);
    return inline_string(vm, text, length, hash);
}

static ObjString *intern(VM *vm, ObjString *string) {
    string->is_interned = true;
    table_set(&vm->strings, string, NULL_VAL);
    return string;
}

ObjString *copy_string(VM *vm, const char *chars, int length) {
    uint32_t hash = hash_string(chars, length);
    ObjString *interned = table_find_string(&vm->strings, chars, length, hash);
    if (interned) return interned;
    return intern(vm, string_from(vm, chars, length, hash));
}

ObjString *take_string(VM *vm, char *chars, int length) {
    uint32_t hash = hash_string(chars, length);
    ObjString *interned = table_find_string(&vm->strings, chars, length, hash);
    if (interned) {
        free(chars);
        return interned;
    }
    return intern(vm, heap_string(vm, chars, length, hash));
}

ObjString *new_text(VM *vm, const char *chars, int length) {
    return string_from(vm, chars, length, 0);
}

ObjString *take_text(VM *vm, char *chars, int length) {
    if (length <= MAX_INLINE_TEXT) {
        ObjString *string = inline_string(vm, chars, length, 0);
        free(chars);
        return string;
    }
    return heap_string(vm, chars, length, 0);
}

ObjString *number_text(VM *vm, double number) {
    char text[64];
    int length = format_number(text, sizeof(text), number);
    return inline_string(vm, text, length, 0);
}

/* Two flat strings that are no longer than this together are copied at once,
   which takes no more memory than keeping both. */
#define SHORT_JOIN 23

static inline void copy_short_text(char *to, const char *from, int length) {
    if (length >= 8) {
        uint64_t start, end;
        memcpy(&start, from, 8);
        memcpy(&end, from + length - 8, 8);
        if (length > 16) memcpy(to + 8, from + 8, 8);
        memcpy(to, &start, 8);
        memcpy(to + length - 8, &end, 8);
    } else if (length >= 4) {
        uint32_t start, end;
        memcpy(&start, from, 4);
        memcpy(&end, from + length - 4, 4);
        memcpy(to, &start, 4);
        memcpy(to + length - 4, &end, 4);
    } else if (length > 0) {
        to[0] = from[0];
        to[length / 2] = from[length / 2];
        to[length - 1] = from[length - 1];
    }
}

static ObjString *join_short(VM *vm, ObjString *a, ObjString *b, int length) {
    ObjString *string = (ObjString *)allocate_object(
        vm, offsetof(ObjString, right) + (size_t)length + 1, OBJ_STRING);
    string->length = length;
    string->capacity = length;
    string->hash = 0;
    string->is_rope = false;
    string->is_interned = false;
    string->global_slot = 0;
    char *own = string_inline_text(string);
    copy_short_text(own, a->chars, a->length);
    copy_short_text(own + a->length, b->chars, b->length);
    own[length] = '\0';
    string->chars = own;
    return string;
}

ObjString *concat_strings(VM *vm, ObjString *a, ObjString *b) {
    if (!vm || !a || !b) return NULL;
    if (b->length > INT_MAX - a->length) {
        vm_runtime_error(vm, "Concatenated string is too large.");
        return NULL;
    }
    int length = a->length + b->length;
    /* A rope is small, but its text could never be flattened within the
       memory limit. Doubling a string in a loop reaches this quickly. */
    if (vm->memory_limit != 0 && (size_t)length >= vm->memory_limit) {
        gc_memory_limit_reached(vm, (size_t)length + 1);
        return NULL;
    }
    ObjString *string;
    if (length <= SHORT_JOIN && !a->is_rope && !b->is_rope) {
        string = join_short(vm, a, b, length);
        return vm->memory_limit_reported ? NULL : string;
    }
    string = (ObjString *)allocate_object(vm, sizeof(ObjString), OBJ_STRING);
    string->length = length;
    string->capacity = 0;
    string->hash = 0;
    string->is_rope = true;
    string->is_interned = false;
    string->global_slot = 0;
    string->left = a;
    string->right = b;
    /* The dispatch loop checks for NULL here, so it stops at once. */
    if (vm->memory_limit_reported) return NULL;
    return string;
}

/* ========================================================================
 * Functions, Closures, Upvalues, Natives
 * ======================================================================== */
ObjFunction *new_function(VM *vm) {
    ObjFunction *fn = (ObjFunction *)allocate_object(vm, sizeof(ObjFunction), OBJ_FUNCTION);
    fn->arity = 0;
    fn->upvalue_count = 0;
    fn->reg_count = 0;
    fn->name = NULL;
    fn->source_name = NULL;
    chunk_init(&fn->chunk);
    return fn;
}

ObjClosure *new_closure(VM *vm, ObjFunction *function) {
    int uv_count = function->upvalue_count;
    size_t size = sizeof(ObjClosure) + sizeof(ObjUpvalue *) * uv_count;
    ObjClosure *closure = (ObjClosure *)allocate_object(vm, size, OBJ_CLOSURE);
    closure->function = function;
    closure->upvalue_count = uv_count;
    for (int i = 0; i < uv_count; i++) {
        closure->upvalues[i] = NULL;
    }
    return closure;
}

ObjUpvalue *new_upvalue(VM *vm, Value *slot) {
    ObjUpvalue *upvalue = (ObjUpvalue *)allocate_object(vm, sizeof(ObjUpvalue), OBJ_UPVALUE);
    upvalue->location = slot;
    upvalue->closed = NULL_VAL;
    upvalue->next = NULL;
    return upvalue;
}

ObjNative *new_native(VM *vm, NativeFn function, ObjString *name, int arity) {
    ObjNative *native = (ObjNative *)allocate_object(vm, sizeof(ObjNative), OBJ_NATIVE);
    native->function = function;
    native->name = name;
    native->arity = arity;
    native->copy_args = true;
    native->switches = false;
    native->userdata = NULL;
    native->userdata_finalizer = NULL;
    return native;
}

ObjFFI *new_ffi(VM *vm, void *c_func, ObjString *name, int arity) {
    ObjFFI *ffi = (ObjFFI *)allocate_object(vm, sizeof(ObjFFI), OBJ_FFI);
    ffi->c_function = c_func;
    ffi->name = name;
    ffi->arity = arity;
    return ffi;
}

ObjNativeHandle *new_native_handle(VM *vm, ObjString *type_name, void *data,
                                   NativeHandleFinalizer finalizer) {
    ObjNativeHandle *handle = (ObjNativeHandle *)allocate_object(vm, sizeof(ObjNativeHandle),
                                                                OBJ_NATIVE_HANDLE);
    handle->data = data;
    handle->type_name = type_name;
    handle->methods = NULL;
    handle->finalizer = finalizer;
    vm_push(vm, OBJ_VAL(handle));
    handle->methods = new_dict(vm);
    gc_write_barrier(vm, (Obj *)handle, OBJ_VAL(handle->methods));
    vm_pop(vm);
    return handle;
}

/* ========================================================================
 * Arrays
 * ======================================================================== */
ObjArray *new_array_with_room(VM *vm, int room) {
    bool is_inline = room > 0 && room <= MAX_INLINE_ITEMS;
    size_t items_size = sizeof(Value) * (size_t)(room > 0 ? room : 0);
    ObjArray *array = (ObjArray *)allocate_object(
        vm, sizeof(ObjArray) + (is_inline ? items_size : 0), OBJ_ARRAY);
    array->count = 0;
    array->capacity = 0;
    array->items = NULL;
    if (is_inline) {
        /* The slot can be larger than what was asked for. */
        array->capacity = (int)((object_size((Obj *)array) - sizeof(ObjArray)) / sizeof(Value));
        array->items = (Value *)(array + 1);
    } else if (room > 0) {
        array->items = (Value *)malloc(items_size);
        if (!array->items) mg_fatal("Out of memory allocating an array.");
        array->capacity = room;
        vm_track_allocation(vm, items_size);
    }
    return array;
}

ObjArray *new_array(VM *vm) {
    return new_array_with_room(vm, 0);
}

void array_push(VM *vm, ObjArray *array, Value value) {
    if (!vm || !array) return;
    if (array->count == INT_MAX) {
        mg_fatal("Array is too large.");
    }
    if (array->capacity < array->count + 1) {
        int old_cap = array->capacity;
        if (old_cap > INT_MAX / 2) {
            mg_fatal("Array is too large.");
        }
        int new_cap = array->capacity < 8 ? 8 : array->capacity * 2;
        if ((size_t)new_cap > SIZE_MAX / sizeof(Value)) {
            mg_fatal("Array is too large.");
        }
        bool was_inline = array_is_inline(array);
        Value *items = (Value *)realloc(was_inline ? NULL : array->items,
                                        sizeof(Value) * (size_t)new_cap);
        if (!items) {
            mg_fatal("Out of memory growing array.");
        }
        if (was_inline) {
            memcpy(items, array->items, sizeof(Value) * (size_t)array->count);
            old_cap = 0;
        }
        array->items = items;
        array->capacity = new_cap;
        vm_track_allocation(vm, sizeof(Value) * (size_t)(new_cap - old_cap));
    }
    array->items[array->count++] = value;
    gc_write_barrier_slot(vm, (Obj *)array, array->count, array->count - 1, value);
}

Value array_get(ObjArray *array, int index) {
    if (index < 0 || index >= array->count) return NULL_VAL;
    return array->items[index];
}

void array_set(VM *vm, ObjArray *array, int index, Value value) {
    if (!vm || !array) return;
    if (index < 0 || index >= array->count) return;
    array->items[index] = value;
    gc_write_barrier_slot(vm, (Obj *)array, array->count, index, value);
}

/* ========================================================================
 * Dictionaries
 * ======================================================================== */
/* An entry past entry_count never matches a key, for the sake of `recent`. */
static void dict_start_recent(ObjDict *dict) {
    dict->recent[0] = 0;
    dict->recent[1] = 1;
    for (int i = dict->entry_count; i < 2; i++) dict->entries[i].key = DICT_DELETED_KEY;
}

ObjDict *new_dict_with_room(VM *vm, int room) {
    int inline_room = room < 2 ? 2 : room > SMALL_DICT_ENTRIES ? 2 : room;
    ObjDict *dict = (ObjDict *)allocate_object(
        vm, sizeof(ObjDict) + sizeof(DictEntry) * (size_t)inline_room, OBJ_DICT);
    dict->count = 0;
    dict->entry_count = 0;
    /* The slot can be larger than what was asked for. */
    dict->entry_capacity =
        (int)((object_size((Obj *)dict) - sizeof(ObjDict)) / sizeof(DictEntry));
    dict->capacity = 0;
    dict->version = 1;
    dict->keys_added = 0;
    dict->read_only = false;
    dict->entries = (DictEntry *)(dict + 1);
    dict_start_recent(dict);
    if (room > dict->entry_capacity) dict_adjust_capacity(vm, dict, room);
    return dict;
}

ObjDict *new_dict(VM *vm) {
    return new_dict_with_room(vm, 0);
}

/* The form a dict stores `key` in, or false when it cannot be a key: null,
   which means a missing key, and NaN, which equals nothing. A whole number
   that fits an int is stored as an int and -0 as 0, so equal numbers are one
   key whichever way they were made. */
static bool dict_normalize_key(Value key, Value *out) {
    if (IS_NULL(key)) return false;
    if (IS_NUMBER(key)) {
        double number = AS_DOUBLE(key);
        if (number != number) return false;
        if (number >= (double)INT32_MIN && number <= (double)INT32_MAX) {
            int32_t whole = (int32_t)number;
            if ((double)whole == number) {
                *out = INT_VAL(whole);
                return true;
            }
        }
    }
    *out = key;
    return true;
}

/* A string's own hash, or a mix of the bits of a stored (normalized) key. */
static uint32_t dict_key_hash(Value key) {
    if (IS_STRING(key)) return string_hash(AS_STRING(key));
    uint64_t x = (uint64_t)key;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (uint32_t)x;
}

static bool dict_keys_equal(Value a, Value b) {
    return a == b || (IS_STRING(a) && IS_STRING(b) && strings_equal(AS_STRING(a), AS_STRING(b)));
}

bool dict_key_is_valid(Value key) {
    Value normalized;
    return dict_normalize_key(key, &normalized);
}

/* The entry of a stored (normalized) key, or NULL. *index_slot becomes the
   place in the index table where the key is or belongs, if there is a table. */
static DictEntry *dict_find_entry_value(ObjDict *dict, Value key, uint32_t key_hash,
                                        int *index_slot) {
    if (dict->capacity == 0) {
        DictEntry *end = dict->entries + dict->entry_count;
        for (DictEntry *entry = dict->entries; entry < end; entry++) {
            if (entry->key == key ||
                (entry->hash == key_hash && dict_keys_equal(entry->key, key))) return entry;
        }
        return NULL;
    }
    const int32_t *index = dict_index(dict);
    uint32_t mask = (uint32_t)dict->capacity - 1;
    uint32_t at = key_hash & mask;
    int tombstone_slot = -1;
    for (;;) {
        int32_t slot = index[at];
        if (slot == 0) {
            *index_slot = (tombstone_slot >= 0) ? tombstone_slot : (int)at;
            return NULL;
        } else if (slot == TOMBSTONE_IDX) {
            if (tombstone_slot < 0) tombstone_slot = (int)at;
        } else {
            DictEntry *entry = &dict->entries[slot - 1];
            if (entry->key == key || (entry->hash == key_hash && dict_keys_equal(entry->key, key))) {
                *index_slot = (int)at;
                return entry;
            }
        }
        at = (at + 1) & mask;
    }
}

DictEntry *dict_find_entry(ObjDict *dict, ObjString *key) {
    int index_slot;
    return dict_find_entry_value(dict, OBJ_VAL(key), string_hash(key), &index_slot);
}

/* Moves the active entries to a new block with room for `room` of them, and
   drops the deleted ones. */
void dict_adjust_capacity(VM *vm, ObjDict *dict, int room) {
    if (room < dict->count) room = dict->count;
    if (room < SMALL_DICT_ENTRIES) room = SMALL_DICT_ENTRIES;
    int capacity = 0;
    if (room > SMALL_DICT_ENTRIES) {
        capacity = 16;
        while (capacity / 4 * 3 < room) {
            if (capacity > INT_MAX / 2) mg_fatal("Dictionary is too large.");
            capacity *= 2;
        }
        room = capacity / 4 * 3;
    }
    size_t old_size = dict_block_size(dict);
    size_t entries_size = sizeof(DictEntry) * (size_t)room;
    size_t index_size = sizeof(int32_t) * (size_t)capacity;
    DictEntry *entries = (DictEntry *)malloc(entries_size + index_size);
    if (!entries) mg_fatal("Out of memory growing dictionary.");
    int32_t *index = (int32_t *)(entries + room);
    if (capacity != 0) memset(index, 0, index_size);

    int new_count = 0;
    for (int i = 0; i < dict->entry_count; i++) {
        DictEntry *entry = &dict->entries[i];
        if (entry->key == DICT_DELETED_KEY) continue;
        entries[new_count++] = *entry;
        if (capacity == 0) continue;
        uint32_t at = entry->hash & (uint32_t)(capacity - 1);
        while (index[at] != 0) at = (at + 1) & (uint32_t)(capacity - 1);
        index[at] = new_count;
    }

    if (new_count != dict->entry_count) gc_slots_moved(vm, (Obj *)dict);
    if (!dict_is_inline(dict)) free(dict->entries);
    dict->entries = entries;
    dict->entry_count = new_count;
    dict->entry_capacity = room;
    dict->capacity = capacity;
    dict->version++;
    dict_start_recent(dict);
    /* Unsigned wrap-around makes a smaller block subtract. */
    vm_track_allocation(vm, entries_size + index_size - old_size);
}

void dict_clear(ObjDict *dict) {
    if (dict->capacity != 0) {
        memset(dict_index(dict), 0, sizeof(int32_t) * (size_t)dict->capacity);
    }
    dict->count = 0;
    dict->entry_count = 0;
    dict->version++;
    dict_start_recent(dict);
}

bool dict_get(ObjDict *dict, ObjString *key, Value *value) {
    DictEntry *entry = dict_find_entry(dict, key);
    if (!entry) return false;
    *value = entry->value;
    return true;
}

bool dict_get_value(ObjDict *dict, Value key, Value *value) {
    Value stored;
    if (!dict_normalize_key(key, &stored)) return false;
    int index_slot;
    DictEntry *entry = dict_find_entry_value(dict, stored, dict_key_hash(stored), &index_slot);
    if (!entry) return false;
    *value = entry->value;
    return true;
}

/* Sets a stored (normalized) key. Returns whether the key is new. */
static bool dict_set_entry(VM *vm, ObjDict *dict, Value key, uint32_t key_hash, Value value) {
    if (dict->read_only) return false;
    int index_slot;
    DictEntry *entry = dict_find_entry_value(dict, key, key_hash, &index_slot);
    bool is_new = (entry == NULL);
    if (is_new) {
        if (dict->entry_count == dict->entry_capacity) {
            /* Rebuilding drops the deleted entries, and the dict only grows
               when the others need the room. */
            int room = dict->entry_capacity;
            if (dict->count + 1 > room / 3 * 2) room *= 2;
            dict_adjust_capacity(vm, dict, room);
            dict_find_entry_value(dict, key, key_hash, &index_slot);
        }
        entry = &dict->entries[dict->entry_count++];
        if (dict->capacity != 0) dict_index(dict)[index_slot] = dict->entry_count;
        dict->count++;
        dict->version++;
        dict->keys_added++;
        entry->key = key;
        entry->hash = key_hash;
    }
    entry->value = value;
    Value stored_key = entry->key;
    int slot = (int)(entry - dict->entries);
    if (IS_STRING(stored_key)) dict_remember(dict, slot);
    gc_write_barrier_slot(vm, (Obj *)dict, dict->entry_count, slot, value);
    if (is_new) gc_write_barrier_slot(vm, (Obj *)dict, dict->entry_count, slot, stored_key);
    return is_new;
}

bool dict_set(VM *vm, ObjDict *dict, ObjString *key, Value value) {
    return dict_set_entry(vm, dict, OBJ_VAL(key), string_hash(key), value);
}

bool dict_set_value(VM *vm, ObjDict *dict, Value key, Value value) {
    Value stored;
    if (!dict_normalize_key(key, &stored)) return false;
    return dict_set_entry(vm, dict, stored, dict_key_hash(stored), value);
}

static bool dict_delete_entry(ObjDict *dict, Value key, uint32_t key_hash) {
    if (dict->read_only || dict->count == 0) return false;
    int index_slot;
    DictEntry *entry = dict_find_entry_value(dict, key, key_hash, &index_slot);
    if (!entry) return false;
    if (dict->capacity != 0) dict_index(dict)[index_slot] = TOMBSTONE_IDX;
    entry->key = DICT_DELETED_KEY;
    entry->hash = 0;
    entry->value = TRUE_VAL;
    dict->count--;
    dict->version++;
    return true;
}

bool dict_delete(ObjDict *dict, ObjString *key) {
    return dict_delete_entry(dict, OBJ_VAL(key), string_hash(key));
}

bool dict_delete_value(ObjDict *dict, Value key) {
    Value stored;
    if (!dict_normalize_key(key, &stored)) return false;
    return dict_delete_entry(dict, stored, dict_key_hash(stored));
}

/* ========================================================================
 * Structs and Instances
 * ======================================================================== */
ObjStruct *new_struct(VM *vm, ObjString *name) {
    ObjStruct *s = (ObjStruct *)allocate_object(vm, sizeof(ObjStruct), OBJ_STRUCT);
    s->name = name;
    s->methods = NULL;
    s->field_names = NULL;
    s->field_count = 0;
    table_init(&s->field_index);
    vm_push(vm, OBJ_VAL(s));
    s->methods = new_dict(vm);
    gc_write_barrier(vm, (Obj *)s, OBJ_VAL(s->methods));
    vm_pop(vm);
    return s;
}

ObjInstance *new_instance(VM *vm, ObjStruct *klass) {
    ObjInstance *inst = (ObjInstance *)allocate_object(vm, sizeof(ObjInstance) + sizeof(Value) * klass->field_count, OBJ_INSTANCE);
    inst->klass = klass;
    for (int i = 0; i < klass->field_count; i++) {
        inst->fields[i] = NULL_VAL;
    }
    return inst;
}

ObjError *new_error(VM *vm, ObjString *kind, ObjString *message,
                    ObjString *file, int line, ObjString *function,
                    ObjString *hint) {
    vm_push(vm, kind ? OBJ_VAL(kind) : NULL_VAL);
    vm_push(vm, message ? OBJ_VAL(message) : NULL_VAL);
    vm_push(vm, file ? OBJ_VAL(file) : NULL_VAL);
    vm_push(vm, function ? OBJ_VAL(function) : NULL_VAL);
    vm_push(vm, hint ? OBJ_VAL(hint) : NULL_VAL);
    ObjError *err = (ObjError *)allocate_object(vm, sizeof(ObjError), OBJ_ERROR);
    err->kind = kind;
    err->message = message;
    err->file = file;
    err->function = function;
    err->hint = hint;
    err->line = line;
    for (int i = 0; i < 5; i++) {
        vm_pop(vm);
    }
    return err;
}

ObjVMTask *new_vm_task(VM *vm, const char *path) {
    ObjVMTask *task = (ObjVMTask *)allocate_object(vm, sizeof(ObjVMTask), OBJ_VM_TASK);
    size_t path_len = strlen(path);
    task->path = (char *)malloc(path_len + 1);
    if (!task->path) {
        mg_fatal("Out of memory allocating VM task path.");
    }
    memcpy(task->path, path, path_len + 1);
    vm_track_allocation(vm, path_len + 1);
    task->state = VM_TASK_RUNNING;
    task->result = INTERPRET_RUNTIME_ERROR;
    task->started = false;
    task->joined = false;
    atomic_init(&task->cancel_requested, false);
    task->child_vm = NULL;
    task->module_paths = NULL;
    task->module_path_count = 0;
    task->timeout_ms = -1;
    task->memory_limit = 0;
    task->error_kind = NULL;
    task->error_message = NULL;
    task->error_hint = NULL;
#ifdef _WIN32
    task->thread = NULL;
    CRITICAL_SECTION *lock = (CRITICAL_SECTION *)malloc(sizeof(CRITICAL_SECTION));
    if (!lock) {
        mg_fatal("Out of memory allocating VM task lock.");
    }
    InitializeCriticalSection(lock);
    task->lock = lock;
#else
    if (pthread_mutex_init(&task->lock, NULL) != 0) {
        mg_fatal("Could not initialize VM task lock.");
    }
#endif
    return task;
}

#define COROUTINE_SPARE_STACK 32

ObjCoroutine *new_coroutine(VM *vm, ObjClosure *closure) {
    ObjCoroutine *co = (ObjCoroutine *)allocate_object(vm, sizeof(ObjCoroutine), OBJ_COROUTINE);
    co->closure = closure;
    co->state = COROUTINE_NEW;
    /* The registers of its function, and a little for the calls it makes. */
    int registers = closure->function->reg_count;
    co->stack_capacity = (registers > 0 ? registers : MAX_REGISTERS) + COROUTINE_SPARE_STACK;
    co->stack_size = 0;
    co->stack_top = 0;
    co->frames = NULL;
    co->frame_count = 0;
    co->frame_capacity = 0;
    co->open_upvalues = NULL;
    co->stack = (Value *)malloc(sizeof(Value) * (size_t)co->stack_capacity);
    if (!co->stack) {
        mg_fatal("Out of memory allocating coroutine stack.");
    }
    for (int i = 0; i < co->stack_capacity; i++) {
        co->stack[i] = NULL_VAL;
    }
    vm_track_allocation(vm, sizeof(Value) * (size_t)co->stack_capacity);
    return co;
}

/* ========================================================================
 * Hash Table (globals, string interning, struct field indexes)
 * ======================================================================== */
void table_init(Table *table) {
    table->count = 0;
    table->capacity = 0;
    table->entries = NULL;
}

void table_free(Table *table) {
    free(table->entries);
    table_init(table);
}

static TableEntry *table_find(TableEntry *entries, int capacity, ObjString *key) {
    uint32_t key_hash = string_hash(key);
    uint32_t index = key_hash & (capacity - 1);
    TableEntry *tombstone = NULL;
    for (;;) {
        TableEntry *entry = &entries[index];
        if (entry->key == NULL) {
            return tombstone != NULL ? tombstone : entry;
        } else if (entry->key == TOMBSTONE_KEY) {
            if (tombstone == NULL) tombstone = entry;
        } else if (entry->hash == key_hash && entry->key == key) {
            return entry;
        }
        index = (index + 1) & (capacity - 1);
    }
}

static void table_adjust(Table *table, int capacity) {
    TableEntry *entries = (TableEntry *)malloc(sizeof(TableEntry) * capacity);
    if (!entries) {
        mg_fatal("Out of memory growing table.");
    }
    for (int i = 0; i < capacity; i++) {
        entries[i].key = NULL;
        entries[i].hash = 0;
        entries[i].value = NULL_VAL;
    }
    table->count = 0;
    for (int i = 0; i < table->capacity; i++) {
        TableEntry *entry = &table->entries[i];
        if (entry->key == NULL || entry->key == TOMBSTONE_KEY) continue;
        TableEntry *dest = table_find(entries, capacity, entry->key);
        dest->key = entry->key;
        dest->hash = entry->hash;
        dest->value = entry->value;
        table->count++;
    }
    free(table->entries);
    table->entries = entries;
    table->capacity = capacity;
}

bool table_get(Table *table, ObjString *key, Value *value) {
    if (table->count == 0) return false;
    TableEntry *entry = table_find(table->entries, table->capacity, key);
    if (entry->key == NULL || entry->key == TOMBSTONE_KEY) return false;
    *value = entry->value;
    return true;
}

/* The entry of a global, or NULL when there is none. The name remembers where
   its entry is (see global_entry in vm.c). */
TableEntry *table_find_global(Table *globals, ObjString *name) {
    if (globals->count == 0) return NULL;
    TableEntry *entry = table_find(globals->entries, globals->capacity, name);
    if (entry->key != name) return NULL;
    name->global_slot = (uint16_t)(entry - globals->entries);
    return entry;
}

bool table_set(Table *table, ObjString *key, Value value) {
    if (table->count + 1 > table->capacity * 3 / 4) {
        /* The count includes deleted entries, which the rebuild drops. The
           table only grows when the others need the room. */
        int live = 0;
        for (int i = 0; i < table->capacity; i++) {
            ObjString *stored = table->entries[i].key;
            if (stored != NULL && stored != TOMBSTONE_KEY) live++;
        }
        int capacity = table->capacity < 8 ? 8 : table->capacity;
        if (live + 1 > capacity / 2) capacity *= 2;
        table_adjust(table, capacity);
    }
    TableEntry *entry = table_find(table->entries, table->capacity, key);
    bool is_new = (entry->key == NULL || entry->key == TOMBSTONE_KEY);
    if (is_new && entry->key != TOMBSTONE_KEY) table->count++;
    entry->key = key;
    entry->hash = string_hash(key);
    entry->value = value;
    return is_new;
}

bool table_delete(Table *table, ObjString *key) {
    if (table->count == 0) return false;
    TableEntry *entry = table_find(table->entries, table->capacity, key);
    if (entry->key == NULL || entry->key == TOMBSTONE_KEY) return false;
    entry->key = TOMBSTONE_KEY;
    entry->hash = 0;
    return true;
}

ObjString *table_find_string(Table *table, const char *chars, int length, uint32_t hash) {
    if (table->count == 0) return NULL;
    uint32_t index = hash & (table->capacity - 1);
    for (;;) {
        TableEntry *entry = &table->entries[index];
        if (entry->key == NULL) {
            return NULL;
        } else if (entry->key == TOMBSTONE_KEY) {
            /* skip tombstones */
        } else if (entry->hash == hash &&
                   !entry->key->is_rope &&
                   entry->key->length == length &&
                   memcmp(entry->key->chars, chars, length) == 0) {
            return entry->key;
        }
        index = (index + 1) & (table->capacity - 1);
    }
}
