/* Heap objects and their allocation: the slab allocator, strings (interned,
 * with ropes for concatenation), arrays, dicts, functions, closures,
 * upvalues, natives, structs, instances, errors, VM tasks and coroutines.
 * Also the value formatter behind print and tostring, and the hash table
 * used for globals, string interning and struct field indexes. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

int format_number(char *buffer, size_t capacity, double number) {
    if (!buffer || capacity == 0) return -1;
    if (isfinite(number) && trunc(number) == number &&
        number >= -9007199254740991.0 && number <= 9007199254740991.0) {
        return snprintf(buffer, capacity, "%.0f", number);
    }
    /* Spelled out, since C runtimes print NaN differently (Windows prints
       0 / 0 as "-nan(ind)"). */
    if (isnan(number)) return snprintf(buffer, capacity, "nan");
    if (isinf(number)) return snprintf(buffer, capacity, number < 0 ? "-inf" : "inf");

    /* Pick the shortest %g representation that parses back to the same
       double. This keeps output readable without the six-digit truncation
       of bare %g. */
    for (int precision = 1; precision <= 17; precision++) {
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

/* Appends a string's bytes, walking rope pieces left to right. */
static void fmt_string(Formatter *f, ObjString *string, bool escaped) {
    ObjString *inline_stack[32];
    ObjString **stack = inline_stack;
    int capacity = 32;
    int count = 0;
    stack[count++] = string;
    while (count > 0) {
        ObjString *current = stack[--count];
        if (!current->is_rope) {
            if (escaped) fmt_escaped(f, current->chars, current->length);
            else fmt_append(f, current->chars, (size_t)current->length);
            continue;
        }
        if (count + 2 > capacity) {
            ObjString **grown = (ObjString **)malloc(sizeof(ObjString *) * (size_t)capacity * 2);
            if (!grown) {
                mg_fatal("Out of memory formatting value.");
            }
            memcpy(grown, stack, sizeof(ObjString *) * (size_t)count);
            if (stack != inline_stack) free(stack);
            stack = grown;
            capacity *= 2;
        }
        stack[count++] = current->right;
        stack[count++] = current->left;
    }
    if (stack != inline_stack) free(stack);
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
    bool bare = true;
    for (int i = 0; i < length && bare; i++) {
        char c = string_char_at(key, i);
        bare = c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (i > 0 && c >= '0' && c <= '9');
        text[i] = c;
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
    int capacity = 64;
    int count = 0;
    ObjString **stack = (ObjString **)malloc(sizeof(ObjString *) * capacity);
    if (!stack) {
        mg_fatal("Out of memory printing string.");
    }

    stack[count++] = string;
    while (count > 0) {
        ObjString *current = stack[--count];
        if (current->is_rope) {
            if (count + 2 > capacity) {
                capacity *= 2;
                ObjString **new_stack = (ObjString **)realloc(stack, sizeof(ObjString *) * capacity);
                if (!new_stack) {
                    free(stack);
                    mg_fatal("Out of memory printing string.");
                }
                stack = new_stack;
            }
            stack[count++] = current->right;
            stack[count++] = current->left;
        } else {
            fwrite(current->chars, sizeof(char), current->length, stdout);
        }
    }
    free(stack);
}

static void copy_string_bytes(ObjString *string, char *dest, int *offset) {
    int capacity = 64;
    int count = 0;
    ObjString **stack = (ObjString **)malloc(sizeof(ObjString *) * capacity);
    if (!stack) {
        mg_fatal("Out of memory flattening string.");
    }

    stack[count++] = string;
    while (count > 0) {
        ObjString *current = stack[--count];
        if (current->is_rope) {
            if (count + 2 > capacity) {
                capacity *= 2;
                ObjString **new_stack = (ObjString **)realloc(stack, sizeof(ObjString *) * capacity);
                if (!new_stack) {
                    free(stack);
                    mg_fatal("Out of memory flattening string.");
                }
                stack = new_stack;
            }
            stack[count++] = current->right;
            stack[count++] = current->left;
        } else {
            memcpy(dest + *offset, current->chars, current->length);
            *offset += current->length;
        }
    }
    free(stack);
}

const char *string_chars(VM *vm, ObjString *string) {
    if (!string->is_rope) return string->chars;

    char *chars = (char *)malloc((size_t)string->length + 1);
    if (!chars) {
        mg_fatal("Out of memory flattening string.");
    }

    int offset = 0;
    copy_string_bytes(string, chars, &offset);
    chars[string->length] = '\0';

    string->chars = chars;
    string->capacity = string->length;
    string->is_rope = false;
    string->left = NULL;
    string->right = NULL;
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

bool values_equal(Value a, Value b) {
    if (a == b) return !IS_NAN_NUMBER(a);
    if (IS_NUMERIC(a) && IS_NUMERIC(b)) return AS_NUMBER(a) == AS_NUMBER(b);
    if (!IS_STRING(a) || !IS_STRING(b)) return false;

    ObjString *sa = AS_STRING(a);
    ObjString *sb = AS_STRING(b);
    if (sa->length != sb->length || sa->hash != sb->hash) return false;
    for (int i = 0; i < sa->length; i++) {
        if (string_char_at(sa, i) != string_char_at(sb, i)) return false;
    }
    return true;
}

/* ========================================================================
 * Slab allocator for small heap objects
 * ======================================================================== */
static const size_t SLAB_CLASS_SIZES[SLAB_CLASS_COUNT] = {
    16, 24, 32, 48, 64, 80, 96, 128, 192, 256, 384, 512, 768, 1024
};

static uint8_t size_class_for_size(size_t size) {
    if (size <= 16) return 0;
    if (size <= 24) return 1;
    if (size <= 32) return 2;
    if (size <= 48) return 3;
    if (size <= 64) return 4;
    if (size <= 80) return 5;
    if (size <= 96) return 6;
    if (size <= 128) return 7;
    if (size <= 192) return 8;
    if (size <= 256) return 9;
    if (size <= 384) return 10;
    if (size <= 512) return 11;
    if (size <= 768) return 12;
    if (size <= 1024) return 13;
    return 255; /* larger than max slab size */
}

static void slab_refill(VM *vm, uint8_t class_idx) {
    size_t chunk_size = SLAB_CLASS_SIZES[class_idx];
    size_t usable = SLAB_SIZE / chunk_size * chunk_size;

    uint8_t *memory = (uint8_t *)malloc(SLAB_SIZE);
    if (!memory) {
        mg_fatal("Out of memory allocating slab.");
    }

    Slab *slab = (Slab *)malloc(sizeof(Slab));
    if (!slab) {
        mg_fatal("Out of memory allocating slab header.");
    }
    slab->memory = memory;
    slab->next = vm->slab_blocks;
    vm->slab_blocks = slab;

    for (size_t offset = 0; offset + chunk_size <= usable; offset += chunk_size) {
        Obj *obj = (Obj *)(memory + offset);
        obj->size_class = class_idx + 1; /* pre-stamp for later reuse */
        obj->next = vm->slab_free_lists[class_idx];
        vm->slab_free_lists[class_idx] = obj;
    }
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
    uint8_t class_idx = size_class_for_size(size);

    if (class_idx < SLAB_CLASS_COUNT) {
        if (__builtin_expect(vm->slab_free_lists[class_idx] == NULL, 0)) {
            slab_refill(vm, class_idx);
        }
        obj = vm->slab_free_lists[class_idx];
        vm->slab_free_lists[class_idx] = obj->next;
    } else {
        obj = (Obj *)malloc(size);
        if (!obj) {
            mg_fatal("Out of memory.");
        }
        obj->size_class = 0;
    }

    obj->type = type;
    obj->is_marked = false;
    obj->is_old = false;
    obj->gc_age = 0;
    obj->alloc_size = size;
    obj->next = vm->young_objects;
    vm->young_objects = obj;
    vm->bytes_allocated += size;
    vm->young_bytes += size;
    return obj;
}

/* ========================================================================
 * Strings (interned via hash table)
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

static uint32_t hash_string_object_continue(uint32_t hash, ObjString *string) {
    if (string->is_rope) {
        hash = hash_string_object_continue(hash, string->left);
        return hash_string_object_continue(hash, string->right);
    }
    return hash_bytes_continue(hash, string->chars, string->length);
}

static ObjString *allocate_flat_string(VM *vm, char *chars, int length, uint32_t hash) {
    ObjString *string = (ObjString *)allocate_object(vm, sizeof(ObjString), OBJ_STRING);
    string->length = length;
    string->capacity = length;
    string->hash = hash;
    string->is_rope = false;
    string->chars = chars;
    string->left = NULL;
    string->right = NULL;
    vm_track_allocation(vm, (size_t)length + 1);
    table_set(&vm->strings, string, NULL_VAL);
    vm->strings_interned_since_minor++;
    return string;
}

ObjString *copy_string(VM *vm, const char *chars, int length) {
    uint32_t hash = hash_string(chars, length);
    ObjString *interned = table_find_string(&vm->strings, chars, length, hash);
    if (interned) return interned;

    char *heap = (char *)malloc(length + 1);
    if (!heap) {
        mg_fatal("Out of memory allocating string.");
    }
    memcpy(heap, chars, length);
    heap[length] = '\0';
    return allocate_flat_string(vm, heap, length, hash);
}

ObjString *take_string(VM *vm, char *chars, int length) {
    uint32_t hash = hash_string(chars, length);
    ObjString *interned = table_find_string(&vm->strings, chars, length, hash);
    if (interned) {
        free(chars);
        return interned;
    }
    return allocate_flat_string(vm, chars, length, hash);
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
    ObjString *string = (ObjString *)allocate_object(vm, sizeof(ObjString), OBJ_STRING);
    string->length = length;
    string->capacity = 0;
    string->hash = hash_string_object_continue(a->hash, b);
    string->is_rope = true;
    string->chars = NULL;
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

    /* Try free-list first for closures with matching upvalue count */
    ObjClosure *closure = NULL;
    ObjClosure **prev = &vm->closure_free_list;
    for (ObjClosure *c = vm->closure_free_list; c != NULL; c = (ObjClosure *)c->obj.next) {
        if (c->upvalue_count == uv_count) {
            *prev = (ObjClosure *)c->obj.next;
            vm->closure_free_list_count--;
            /* Re-link into live objects list */
            c->obj.next = vm->young_objects;
            vm->young_objects = (Obj *)c;
            c->obj.is_marked = false;
            c->obj.is_old = false;
            c->obj.gc_age = 0;
            c->obj.alloc_size = size;
            closure = c;
            vm->young_bytes += size;
            break;
        }
        prev = (ObjClosure **)&c->obj.next;
    }

    if (!closure) {
        closure = (ObjClosure *)allocate_object(vm, size, OBJ_CLOSURE);
    }

    closure->function = function;
    closure->upvalue_count = uv_count;
    for (int i = 0; i < uv_count; i++) {
        closure->upvalues[i] = NULL;
    }
    return closure;
}

ObjUpvalue *new_upvalue(VM *vm, Value *slot) {
    ObjUpvalue *upvalue = NULL;

    /* Try free-list first */
    if (vm->upvalue_free_list) {
        upvalue = vm->upvalue_free_list;
        vm->upvalue_free_list = upvalue->next;
        vm->upvalue_free_list_count--;
        /* Re-link into live objects list */
        upvalue->obj.next = vm->young_objects;
        vm->young_objects = (Obj *)upvalue;
        upvalue->obj.is_marked = false;
        upvalue->obj.is_old = false;
        upvalue->obj.gc_age = 0;
        upvalue->obj.alloc_size = sizeof(ObjUpvalue);
        vm->young_bytes += sizeof(ObjUpvalue);
    } else {
        upvalue = (ObjUpvalue *)allocate_object(vm, sizeof(ObjUpvalue), OBJ_UPVALUE);
    }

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
ObjArray *new_array(VM *vm) {
    ObjArray *array = (ObjArray *)allocate_object(vm, sizeof(ObjArray), OBJ_ARRAY);
    array->count = 0;
    array->capacity = 0;
    array->items = NULL;
    return array;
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
        Value *items = realloc(array->items, sizeof(Value) * new_cap);
        if (!items) {
            mg_fatal("Out of memory growing array.");
        }
        array->items = items;
        array->capacity = new_cap;
        vm_track_allocation(vm, sizeof(Value) * (new_cap - old_cap));
    }
    array->items[array->count++] = value;
    if (((Obj *)array)->is_old && IS_OBJ(value)) gc_write_barrier(vm, (Obj *)array, value);
}

Value array_get(ObjArray *array, int index) {
    if (index < 0 || index >= array->count) return NULL_VAL;
    return array->items[index];
}

void array_set(VM *vm, ObjArray *array, int index, Value value) {
    if (!vm || !array) return;
    if (index < 0 || index >= array->count) return;
    array->items[index] = value;
    gc_write_barrier(vm, (Obj *)array, value);
}

/* ========================================================================
 * Dictionaries
 * ======================================================================== */
ObjDict *new_dict(VM *vm) {
    ObjDict *dict = (ObjDict *)allocate_object(vm, sizeof(ObjDict), OBJ_DICT);
    dict->count = 0;
    dict->capacity = 0;
    dict->version = 1;
    dict->read_only = false;
    dict->mono_cache_key = NULL;
    dict->mono_cache_entry = NULL;
    dict->mono_cache_value = NULL_VAL;
    dict->indices = NULL;
    dict->entry_count = 0;
    dict->entry_capacity = 0;
    dict->entries = NULL;
    return dict;
}

static bool strings_equal(ObjString *a, ObjString *b) {
    if (a == b) return true;
    if (a->length != b->length || a->hash != b->hash) return false;
    if (!a->is_rope && !b->is_rope) {
        return memcmp(a->chars, b->chars, a->length) == 0;
    }
    for (int i = 0; i < a->length; i++) {
        if (string_char_at(a, i) != string_char_at(b, i)) return false;
    }
    return true;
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
    if (IS_STRING(key)) return AS_STRING(key)->hash;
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

/* Probe the index table for a stored (normalized) key and return the
   matching entry, or NULL. On return, *indices_slot is always set to the
   index-table position where the key belongs (empty, tombstone, or
   matching slot). */
static DictEntry *dict_find_entry_value(ObjDict *dict, Value key, uint32_t key_hash,
                                        int *entry_index, int *indices_slot) {
    if (dict->capacity == 0) {
        *entry_index = -1;
        *indices_slot = -1;
        return NULL;
    }
    uint32_t idx = key_hash & (dict->capacity - 1);
    int tombstone_slot = -1;
    for (;;) {
        int32_t slot = dict->indices[idx];
        if (slot == 0) {
            *indices_slot = (tombstone_slot >= 0) ? tombstone_slot : (int)idx;
            *entry_index = -1;
            return NULL;
        } else if (slot == TOMBSTONE_IDX) {
            if (tombstone_slot < 0) tombstone_slot = (int)idx;
        } else {
            DictEntry *entry = &dict->entries[slot - 1];
            if (entry->key == key || (entry->hash == key_hash && dict_keys_equal(entry->key, key))) {
                *entry_index = slot - 1;
                *indices_slot = (int)idx;
                return entry;
            }
        }
        idx = (idx + 1) & (dict->capacity - 1);
    }
}

DictEntry *dict_find_entry(ObjDict *dict, ObjString *key, int *entry_index, int *indices_slot) {
    return dict_find_entry_value(dict, OBJ_VAL(key), key->hash, entry_index, indices_slot);
}

void dict_adjust_capacity(VM *vm, ObjDict *dict, int capacity) {
    size_t old_indices_size = sizeof(int32_t) * dict->capacity;
    size_t old_entries_size = sizeof(DictEntry) * dict->entry_capacity;
    size_t new_indices_size = sizeof(int32_t) * capacity;
    size_t new_entries_size = sizeof(DictEntry) * capacity;

    int32_t *indices = (int32_t *)calloc(capacity, sizeof(int32_t));
    if (!indices) {
        mg_fatal("Out of memory growing dictionary indices.");
    }
    DictEntry *entries = (DictEntry *)malloc(new_entries_size);
    if (!entries) {
        mg_fatal("Out of memory growing dictionary entries.");
    }

    int new_count = 0;
    for (int i = 0; i < dict->entry_count; i++) {
        DictEntry *entry = &dict->entries[i];
        if (entry->key == DICT_DELETED_KEY) continue;
        uint32_t idx = entry->hash & (capacity - 1);
        while (indices[idx] != 0) idx = (idx + 1) & (capacity - 1);
        entries[new_count] = *entry;
        indices[idx] = new_count + 1;
        new_count++;
    }

    free(dict->indices);
    free(dict->entries);
    dict->indices = indices;
    dict->entries = entries;
    dict->capacity = capacity;
    dict->entry_count = new_count;
    dict->entry_capacity = capacity;
    dict->count = new_count;
    dict->version++;
    dict->mono_cache_key = NULL;
    dict->mono_cache_entry = NULL;
    dict->mono_cache_value = NULL_VAL;
    /* Unsigned wrap-around makes a smaller table subtract. */
    vm_track_allocation(vm, (new_indices_size + new_entries_size) -
                            (old_indices_size + old_entries_size));
}

bool dict_get(ObjDict *dict, ObjString *key, Value *value) {
    int entry_index, indices_slot;
    DictEntry *entry = dict_find_entry(dict, key, &entry_index, &indices_slot);
    if (!entry) return false;
    *value = entry->value;
    return true;
}

bool dict_get_value(ObjDict *dict, Value key, Value *value) {
    Value stored;
    if (!dict_normalize_key(key, &stored)) return false;
    int entry_index, indices_slot;
    DictEntry *entry = dict_find_entry_value(dict, stored, dict_key_hash(stored),
                                             &entry_index, &indices_slot);
    if (!entry) return false;
    *value = entry->value;
    return true;
}

/* Sets a stored (normalized) key. Returns whether the key is new. */
static bool dict_set_entry(VM *vm, ObjDict *dict, Value key, uint32_t key_hash, Value value) {
    if (dict->read_only) return false;
    /* Resize when the active load is too high or the indices table is
       full of active+deleted entries (which would make probing loop). */
    if (dict->count + 1 > dict->capacity * 3 / 4 ||
        dict->entry_count + 1 > dict->capacity) {
        int capacity = dict->capacity < 8 ? 8 : dict->capacity * 2;
        dict_adjust_capacity(vm, dict, capacity);
    }
    int entry_index, indices_slot;
    DictEntry *entry = dict_find_entry_value(dict, key, key_hash, &entry_index, &indices_slot);
    bool is_new = (entry == NULL);
    if (is_new) {
        /* Append a new entry. entry_capacity always equals capacity. */
        entry_index = dict->entry_count++;
        dict->indices[indices_slot] = entry_index + 1;
        dict->count++;
        dict->version++;
        entry = &dict->entries[entry_index];
        entry->key = key;
        entry->hash = key_hash;
    }
    entry->value = value;
    /*
     * Cache the dictionary-owned key, not an equal temporary lookup key such
     * as a rope. Only string keys are cached. Cache pointers are weak and
     * are not traced by GC.
     */
    Value stored_key = entry->key;
    if (IS_STRING(stored_key)) {
        dict->mono_cache_key = AS_STRING(stored_key);
        dict->mono_cache_entry = entry;
        dict->mono_cache_value = value;
    }
    if (((Obj *)dict)->is_old) {
        if (IS_OBJ(value)) gc_write_barrier(vm, (Obj *)dict, value);
        if (IS_OBJ(stored_key) && !AS_OBJ(stored_key)->is_old) {
            gc_write_barrier(vm, (Obj *)dict, stored_key);
        }
    }
    return is_new;
}

bool dict_set(VM *vm, ObjDict *dict, ObjString *key, Value value) {
    return dict_set_entry(vm, dict, OBJ_VAL(key), key->hash, value);
}

bool dict_set_value(VM *vm, ObjDict *dict, Value key, Value value) {
    Value stored;
    if (!dict_normalize_key(key, &stored)) return false;
    return dict_set_entry(vm, dict, stored, dict_key_hash(stored), value);
}

static bool dict_delete_entry(ObjDict *dict, Value key, uint32_t key_hash) {
    if (dict->read_only || dict->count == 0) return false;
    int entry_index, indices_slot;
    DictEntry *entry = dict_find_entry_value(dict, key, key_hash, &entry_index, &indices_slot);
    if (!entry) return false;
    dict->indices[indices_slot] = TOMBSTONE_IDX;
    entry->key = DICT_DELETED_KEY;
    entry->hash = 0;
    entry->value = TRUE_VAL;
    dict->count--;
    dict->version++;
    dict->mono_cache_key = NULL;
    dict->mono_cache_entry = NULL;
    dict->mono_cache_value = NULL_VAL;
    return true;
}

bool dict_delete(ObjDict *dict, ObjString *key) {
    return dict_delete_entry(dict, OBJ_VAL(key), key->hash);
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

ObjCoroutine *new_coroutine(VM *vm, ObjClosure *closure) {
    ObjCoroutine *co = (ObjCoroutine *)allocate_object(vm, sizeof(ObjCoroutine), OBJ_COROUTINE);
    co->closure = closure;
    co->state = COROUTINE_NEW;
    co->stack_capacity = 1024;
    co->stack_size = 0;
    co->stack_top = 0;
    co->stack = (Value *)malloc(sizeof(Value) * (size_t)co->stack_capacity);
    if (!co->stack) {
        mg_fatal("Out of memory allocating coroutine stack.");
    }
    for (int i = 0; i < co->stack_capacity; i++) {
        co->stack[i] = NULL_VAL;
    }
    vm_track_allocation(vm, sizeof(Value) * (size_t)co->stack_capacity);
    memset(co->frames, 0, sizeof(co->frames));
    co->frame_count = 0;
    co->open_upvalues = NULL;
    co->yield_count = 0;
    for (int i = 0; i < 256; i++) {
        co->yield_values[i] = NULL_VAL;
    }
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
    uint32_t index = key->hash & (capacity - 1);
    uint32_t key_hash = key->hash;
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

bool table_set(Table *table, ObjString *key, Value value) {
    if (table->count + 1 > table->capacity * 3 / 4) {
        int capacity = table->capacity < 8 ? 8 : table->capacity * 2;
        table_adjust(table, capacity);
    }
    TableEntry *entry = table_find(table->entries, table->capacity, key);
    bool is_new = (entry->key == NULL || entry->key == TOMBSTONE_KEY);
    if (is_new && entry->key != TOMBSTONE_KEY) table->count++;
    entry->key = key;
    entry->hash = key->hash;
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
