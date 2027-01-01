/* ========================================================================
 * The virtual machine: the built-in functions and modules, VM setup and
 * teardown, errors and stack traces, the register-based dispatch loop, and
 * the public embedding API. Dispatch uses computed goto (a GNU C extension
 * that GCC and Clang support). The switch-dispatch fallback for other
 * compilers is an unsupported work in progress.
 * ======================================================================== */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <stdint.h>
#include <ctype.h>
#include <time.h>
#include <errno.h>
#include <float.h>
#include <limits.h>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "magnesium.h"

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#else
  #include <dlfcn.h>
  #include <unistd.h>
#endif

/* Forward declaration for gc_free_all */
extern void gc_free_all(VM *vm);

/* Forward declarations */
static InterpretResult vm_execute(VM *vm);
static Value native_task_run(VM *vm, int arg_count, Value *args);
static Value native_coroutine_create(VM *vm, int arg_count, Value *args);
static Value native_coroutine_resume(VM *vm, int arg_count, Value *args);
static Value native_coroutine_yield(VM *vm, int arg_count, Value *args);
static Value native_coroutine_status(VM *vm, int arg_count, Value *args);
static inline void ensure_stack(VM *vm, int needed);
static void close_upvalues(VM *vm, Value *last);
static void free_context_slots(VM *vm);
static inline bool dict_get_field(ObjDict *dict, ObjString *key, Value *out);

/* Calls and loop back edges check for vm.cancel and an expired deadline once
   per this many. */
#define INTERRUPT_CHECK_INTERVAL 1024

/* ========================================================================
 * Error text. Messages, paths and traces can be any length, so they are
 * built as heap strings rather than in fixed buffers that would cut them off.
 * ======================================================================== */

/* Formats into a new heap string. Returns NULL when out of memory. */
static char *mg_vformat(const char *format, va_list args) {
    va_list measure;
    va_copy(measure, args);
    int length = vsnprintf(NULL, 0, format, measure);
    va_end(measure);
    if (length < 0) return NULL;
    char *text = (char *)malloc((size_t)length + 1);
    if (!text) return NULL;
    vsnprintf(text, (size_t)length + 1, format, args);
    return text;
}

static char *mg_format(const char *format, ...) {
    va_list args;
    va_start(args, format);
    char *text = mg_vformat(format, args);
    va_end(args);
    return text;
}

/* A heap copy of `path` with backslashes turned into '/', or NULL. */
static char *normalized_path_dup(const char *path) {
    if (!path) path = "";
    size_t length = strlen(path);
    char *copy = (char *)malloc(length + 1);
    if (!copy) return NULL;
    for (size_t i = 0; i < length; i++) {
        copy[i] = path[i] == '\\' ? '/' : path[i];
    }
    copy[length] = '\0';
    return copy;
}

/* A VM error text points at one of these when it owns no heap string. */
static char no_error_text[] = "";
static char error_text_out_of_memory[] = "Out of memory while reporting an error.";

/* Stores `text`, a heap string the VM takes over, in an error text slot, or
   `fallback` when `text` is NULL. */
static void set_error_text(char **slot, char *text, char *fallback) {
    if (*slot && *slot != no_error_text && *slot != error_text_out_of_memory) {
        free(*slot);
    }
    *slot = text ? text : fallback;
}

static void report_runtime_error(VM *vm, const char *kind, const char *hint, char *message);
static void describe_value(VM *vm, Value value, char *out, size_t size);

static MG_NOINLINE Value invoke_native_with_stable_args(
    VM *vm, ObjNative *native, int arg_count, Value *args) {
    if (arg_count < 0 || arg_count > MAX_REGISTERS) {
        vm_runtime_error(vm, "A native function cannot take %d arguments.", arg_count);
        return NULL_VAL;
    }

    Value stable_args[MAX_REGISTERS];
    memcpy(stable_args, args, sizeof(Value) * (size_t)arg_count);
    NativeArgRoot root = {stable_args, arg_count, vm->native_arg_roots};
    vm->native_arg_roots = &root;
    Value result = native->function(vm, arg_count, stable_args);
    vm->native_arg_roots = root.previous;
    return result;
}

/* Records that `native` is running, and returns the one that called it, if
   any. From here on, C code of the host or the library can hold new objects in
   variables the collector cannot see. */
static inline ObjNative *enter_native(VM *vm, ObjNative *native) {
    ObjNative *outer = vm->calling_native;
    if (__builtin_expect(!outer, 1)) vm->native_from = vm->young_count;
    vm->calling_native = native;
    return outer;
}

static inline Value invoke_native(VM *vm, ObjNative *native,
                                  int arg_count, Value *args) {
    ObjNative *outer = enter_native(vm, native);
    Value result = __builtin_expect(!native->copy_args || arg_count == 0, 1)
        ? native->function(vm, arg_count, args)
        : invoke_native_with_stable_args(vm, native, arg_count, args);
    vm->calling_native = outer;
    return result;
}

/* ========================================================================
 * Native Functions
 * ======================================================================== */
static Value native_print(VM *vm, int arg_count, Value *args) {
    (void)vm;
    for (int i = 0; i < arg_count; i++) {
        if (i > 0) printf("\t");
        print_value(args[i]);
    }
    printf("\n");
    return NULL_VAL;
}

static const char *value_type_name(Value value) {
    if (IS_NULL(value)) return "null";
    if (IS_BOOL(value)) return "bool";
    if (IS_NUMERIC(value)) return "number";
    if (!IS_OBJ(value)) return "unknown";

    switch (AS_OBJ(value)->type) {
        case OBJ_STRING:    return "string";
        case OBJ_ARRAY:     return "array";
        case OBJ_DICT:      return "dict";
        case OBJ_FUNCTION:
        case OBJ_CLOSURE:   return "function";
        case OBJ_UPVALUE:   return "upvalue";
        case OBJ_NATIVE:    return "native";
        case OBJ_FFI:       return "ffi";
        case OBJ_NATIVE_HANDLE: return "native_handle";
        case OBJ_STRUCT:    return "struct";
        case OBJ_INSTANCE:  return "instance";
        case OBJ_ERROR:     return "error";
        case OBJ_VM_TASK:   return "vm_task";
        case OBJ_COROUTINE: return "coroutine";
    }
    return "object";
}

/* Convert a language number to a C index/count without invoking undefined
   behavior for NaN, infinities, or values outside the C int range. */
static bool numeric_to_int(Value value, int *out) {
    if (!out || !IS_NUMERIC(value)) return false;
    if (IS_INT(value)) {
        *out = AS_INT(value);
        return true;
    }
    double number = AS_DOUBLE(value);
    if (!isfinite(number) || number < (double)INT32_MIN ||
        number > (double)INT32_MAX) {
        return false;
    }
    *out = (int)number;
    return true;
}

/* Whether `number` is an index into `count` items, which *index then holds. */
static MG_ALWAYS_INLINE bool index_from_double(double number, int count, int *index) {
#if defined(__SSE2__)
    /* Out of range this gives INT_MIN, where a cast in C is undefined. */
    int whole = _mm_cvttsd_si32(_mm_set_sd(number));
    *index = whole;
    return (uint32_t)whole < (uint32_t)count && (double)whole == number;
#else
    if (!(number >= 0.0 && number < (double)count)) return false;
    *index = (int)number;
    return (double)*index == number;
#endif
}

/* A position or a count, which has to be a whole number. */
static bool whole_to_int(Value value, int *out) {
    return numeric_to_int(value, out) && (double)*out == AS_NUMBER(value);
}

/* The order of two strings, byte by byte: below 0, 0 or above 0. */
static int compare_strings(VM *vm, ObjString *a, ObjString *b) {
    if (a == b) return 0;
    const char *a_chars = string_chars(vm, a);
    const char *b_chars = string_chars(vm, b);
    int shorter = a->length < b->length ? a->length : b->length;
    int order = memcmp(a_chars, b_chars, (size_t)shorter);
    if (order != 0) return order;
    return a->length < b->length ? -1 : a->length > b->length;
}

static inline int32_t int32_mod_nonzero(int32_t a, int32_t b) {
    return (a == INT32_MIN && b == -1) ? 0 : a % b;
}

#if defined(__SIZEOF_INT128__) && __SIZEOF_INT128__ >= 16
#define MG_FASTMOD_RECIPROCAL(divisor) \
    (UINT64_MAX / (uint64_t)(divisor) + UINT64_C(1))
static const uint64_t fastmod_reciprocal[] = {
    0,
    MG_FASTMOD_RECIPROCAL(1),  MG_FASTMOD_RECIPROCAL(2),
    MG_FASTMOD_RECIPROCAL(3),  MG_FASTMOD_RECIPROCAL(4),
    MG_FASTMOD_RECIPROCAL(5),  MG_FASTMOD_RECIPROCAL(6),
    MG_FASTMOD_RECIPROCAL(7),  MG_FASTMOD_RECIPROCAL(8),
    MG_FASTMOD_RECIPROCAL(9),  MG_FASTMOD_RECIPROCAL(10),
    MG_FASTMOD_RECIPROCAL(11), MG_FASTMOD_RECIPROCAL(12),
    MG_FASTMOD_RECIPROCAL(13), MG_FASTMOD_RECIPROCAL(14),
    MG_FASTMOD_RECIPROCAL(15), MG_FASTMOD_RECIPROCAL(16),
};
#undef MG_FASTMOD_RECIPROCAL
#endif

static MG_ALWAYS_INLINE int32_t int32_mod_immediate_nonzero(int32_t value,
                                                            int32_t divisor) {
#if defined(__SIZEOF_INT128__) && __SIZEOF_INT128__ >= 16
    uint32_t divisor_magnitude =
        divisor < 0 ? (uint32_t)(-(int64_t)divisor) : (uint32_t)divisor;
    if (__builtin_expect(divisor_magnitude <= 16, 1)) {
        uint32_t value_magnitude =
            value < 0 ? (uint32_t)(-(int64_t)value) : (uint32_t)value;
        uint64_t low = fastmod_reciprocal[divisor_magnitude] *
                       (uint64_t)value_magnitude;
        uint32_t remainder = (uint32_t)(
            ((unsigned __int128)low * divisor_magnitude) >> 64);
        return value < 0 ? -(int32_t)remainder : (int32_t)remainder;
    }
#endif
    return int32_mod_nonzero(value, divisor);
}

static bool ffi_read_number_arg(VM *vm, ObjFFI *ffi, int index, Value value, double *out) {
    if (!IS_NUMERIC(value)) {
        char what[128];
        describe_value(vm, value, what, sizeof(what));
        vm_runtime_error(vm, "The C function %s needs a number for argument %d, but got %s.",
                         ffi->name->chars, index + 1, what);
        return false;
    }
    *out = AS_NUMBER(value);
    return true;
}

static ObjString *current_file_name(VM *vm) {
    if (vm->frame_count == 0) {
        return copy_string(vm, "<host>", 6);
    }
    ObjFunction *fn = vm->frames[vm->frame_count - 1].closure->function;
    ObjString *name = fn->source_name ? fn->source_name : fn->name;
    if (!name) return copy_string(vm, "<script>", 8);
    const char *chars = string_chars(vm, name);
    bool needs_normalize = false;
    for (int i = 0; i < name->length; i++) {
        if (chars[i] == '\\') {
            needs_normalize = true;
            break;
        }
    }
    if (!needs_normalize) return name;
    char *normalized = (char *)malloc((size_t)name->length + 1);
    if (!normalized) {
        mg_fatal("Out of memory normalizing path.");
    }
    for (int i = 0; i < name->length; i++) {
        normalized[i] = chars[i] == '\\' ? '/' : chars[i];
    }
    normalized[name->length] = '\0';
    return take_string(vm, normalized, name->length);
}

static ObjString *current_function_name(VM *vm) {
    if (vm->frame_count == 0) {
        return copy_string(vm, "<host>", 6);
    }
    ObjFunction *fn = vm->frames[vm->frame_count - 1].closure->function;
    /* An anonymous function, printed as <fn> like its value. */
    if (!fn->name) return copy_string(vm, "<fn>", 4);
    if (!fn->source_name || fn->name != fn->source_name) {
        return fn->name;
    }
    return copy_string(vm, "script", 6);
}

static int current_line_number(VM *vm) {
    if (vm->frame_count == 0) return 0;
    CallFrame *frame = &vm->frames[vm->frame_count - 1];
    ObjFunction *fn = frame->closure->function;
    int offset = (int)(frame->ip - fn->chunk.code - 1);
    if (offset < 0 || offset >= fn->chunk.count) return 0;
    return fn->chunk.lines[offset];
}

static Value make_error_value(VM *vm, const char *kind, const char *message, const char *hint) {
    ObjString *kind_str = copy_string(vm, kind, (int)strlen(kind));
    vm_push(vm, OBJ_VAL(kind_str));
    ObjString *message_str = copy_string(vm, message, (int)strlen(message));
    vm_push(vm, OBJ_VAL(message_str));
    ObjString *hint_str = hint ? copy_string(vm, hint, (int)strlen(hint)) : NULL;
    vm_push(vm, hint_str ? OBJ_VAL(hint_str) : NULL_VAL);
    ObjString *file = current_file_name(vm);
    vm_push(vm, OBJ_VAL(file));
    ObjString *function = current_function_name(vm);
    vm_push(vm, OBJ_VAL(function));
    ObjError *error = new_error(vm, kind_str, message_str, file,
                                current_line_number(vm), function, hint_str);
    for (int i = 0; i < 5; i++) {
        vm_pop(vm);
    }
    return OBJ_VAL(error);
}

Value mg_error_value(VM *vm, const char *kind, const char *message, const char *hint) {
    if (!vm) return NULL_VAL;
    return make_error_value(vm, kind ? kind : "Error", message ? message : "", hint);
}

static Value make_errorf_value(VM *vm, const char *kind, const char *hint,
                               const char *format, ...) {
    va_list args;
    va_start(args, format);
    char *message = mg_vformat(format, args);
    va_end(args);
    Value error = make_error_value(vm, kind, message ? message : format, hint);
    free(message);
    return error;
}

/* In a sandboxed VM (vm_set_sandbox), built-ins that reach outside the VM
   return a PermissionError naming `what` instead of running. */
static bool sandbox_denies(VM *vm, const char *what, Value *error) {
    if (!vm->sandboxed) return false;
    *error = make_errorf_value(vm, "PermissionError",
                               "The host runs this script in a sandbox.",
                               "%s is not allowed in a sandbox.", what);
    return true;
}

/* Before memory grows by `bytes` where a collection is safe: collects when
   the growth would pass the memory limit (vm_set_memory_limit), and reports
   a MemoryError when it still would. True means it must not grow. */
static bool memory_limit_refuses(VM *vm, size_t bytes) {
    if (vm->memory_limit == 0) return false;
    if (vm->memory_limit_reported) return true;
    if (!vm->memory_limit_crossed && bytes <= vm->memory_limit &&
        vm->bytes_allocated <= vm->memory_limit - bytes) {
        return false;
    }
    if (bytes <= vm->memory_limit) gc_major_collect(vm);
    return gc_memory_limit_reached(vm, bytes);
}

static bool require_args(VM *vm, const char *name, int got, int min, int max);
static bool require_string(VM *vm, const char *name, Value value, ObjString **out);
static bool require_array(VM *vm, const char *name, Value value, ObjArray **out);
static void len_type_error(VM *vm, int types, Value value);

static Value native_len(VM *vm, int arg_count, Value *args) {
    if (!require_args(vm, "len", arg_count, 1, 1)) return NULL_VAL;
    if (IS_STRING(args[0])) return NUMBER_VAL(AS_STRING(args[0])->length);
    if (IS_ARRAY(args[0])) return NUMBER_VAL(AS_ARRAY(args[0])->count);
    if (IS_DICT(args[0])) return NUMBER_VAL(AS_DICT(args[0])->count);
    len_type_error(vm, MG_LEN_ANY, args[0]);
    return NULL_VAL;
}

static Value push_value(VM *vm, const char *name, int arg_count, Value *args) {
    ObjArray *array;
    if (!require_args(vm, name, arg_count, 2, 2) ||
        !require_array(vm, name, args[0], &array)) return NULL_VAL;
    array_push(vm, array, args[1]);
    return NULL_VAL;
}

static Value native_push(VM *vm, int arg_count, Value *args) {
    return push_value(vm, "push", arg_count, args);
}

static Value native_array_push(VM *vm, int arg_count, Value *args) {
    return push_value(vm, "array.push", arg_count, args);
}

static Value native_type(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) return NULL_VAL;
    const char *name = value_type_name(args[0]);
    return OBJ_VAL(copy_string(vm, name, (int)strlen(name)));
}

/* Formats any value into a new string, as print would show it. */
static Value formatted_string(VM *vm, Value value) {
    size_t length;
    char *text = format_value(value, &length);
    if (length > INT_MAX) {
        free(text);
        vm_runtime_error(vm, "Value is too large to convert to a string.");
        return NULL_VAL;
    }
    return OBJ_VAL(take_text(vm, text, (int)length));
}

/* The text of a small whole number, which is kept for the next time. */
static ObjString *small_number_text(VM *vm, uint32_t number) {
    if (!vm->int_str_cache) {
        vm->int_str_cache = (ObjString **)calloc(INT_STR_CACHE_SIZE, sizeof(ObjString *));
        vm->int_str_cache_used = (uint32_t *)calloc(INT_STR_CACHE_SIZE, sizeof(uint32_t));
        if (!vm->int_str_cache || !vm->int_str_cache_used) mg_fatal("Out of memory.");
    }
    ObjString *text = vm->int_str_cache[number];
    if (text) return text;
    text = number_text(vm, number);
    vm->int_str_cache[number] = text;
    vm->int_str_cache_used[vm->int_str_cache_used_count++] = number;
    return text;
}

static Value value_to_string(VM *vm, Value value) {
    if (IS_NULL(value)) return OBJ_VAL(copy_string(vm, "null", 4));
    if (IS_BOOL(value)) return OBJ_VAL(copy_string(vm, AS_BOOL(value) ? "true" : "false",
                                                 AS_BOOL(value) ? 4 : 5));
    if (IS_NUMERIC(value)) {
        double number = AS_NUMBER(value);
        if (number >= 0 && number < INT_STR_CACHE_SIZE && (double)(int)number == number) {
            return OBJ_VAL(small_number_text(vm, (uint32_t)number));
        }
        return OBJ_VAL(number_text(vm, number));
    }
    if (IS_STRING(value)) return value;
    return formatted_string(vm, value);
}

static Value native_tostring(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) return OBJ_VAL(copy_string(vm, "", 0));
    return value_to_string(vm, args[0]);
}

static Value native_Err(VM *vm, int arg_count, Value *args) {
    if (!require_args(vm, "Err", arg_count, 2, 3)) return NULL_VAL;
    ObjString *kind;
    ObjString *message;
    if (!require_string(vm, "Err", args[0], &kind) ||
        !require_string(vm, "Err", args[1], &message)) return NULL_VAL;
    ObjString *hint = NULL;
    if (arg_count == 3) {
        if (!require_string(vm, "Err", args[2], &hint)) return NULL_VAL;
    }
    ObjString *file = current_file_name(vm);
    vm_push(vm, OBJ_VAL(file));
    ObjString *function = current_function_name(vm);
    vm_push(vm, OBJ_VAL(function));
    ObjError *error = new_error(vm, kind, message, file,
                                current_line_number(vm), function, hint);
    vm_pop(vm);
    vm_pop(vm);
    return OBJ_VAL(error);
}

static Value native_tonumber(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) return NULL_VAL;
    if (IS_NUMERIC(args[0])) return args[0];
    if (IS_STRING(args[0])) {
        ObjString *string = AS_STRING(args[0]);
        const char *chars = string_chars(vm, string);
        double val;
        if (mg_text_to_number(chars, (size_t)string->length, &val)) {
            return NUMBER_VAL(val);
        }
    }
    return NULL_VAL;
}

/* How many arguments a function takes, as an error says it: "1 argument",
   "no arguments", "at least 2 arguments", "1 or 2 arguments". A negative
   max means no limit. */
static void arity_text(int min, int max, char *out, size_t size) {
    if (min == max) {
        if (min == 0) snprintf(out, size, "no arguments");
        else snprintf(out, size, "%d argument%s", min, min == 1 ? "" : "s");
    } else if (max < 0) {
        snprintf(out, size, "at least %d argument%s", min, min == 1 ? "" : "s");
    } else if (max == min + 1) {
        snprintf(out, size, "%d or %d arguments", min, max);
    } else {
        snprintf(out, size, "%d to %d arguments", min, max);
    }
}

static bool require_args(VM *vm, const char *name, int got, int min, int max) {
    if (got < min || (max >= 0 && got > max)) {
        char takes[48];
        arity_text(min, max, takes, sizeof(takes));
        vm_runtime_error(vm, "%s() takes %s, but this call passes %d.", name, takes, got);
        return false;
    }
    return true;
}

/* The error for an argument of the wrong type: "string.sub() needs a
   string, but got a number (5)." */
static MG_NOINLINE void argument_type_error(VM *vm, const char *name, const char *wanted,
                                            Value value) {
    char what[128];
    describe_value(vm, value, what, sizeof(what));
    vm_runtime_error(vm, "%s() needs %s, but got %s.", name, wanted, what);
}

/* What a function argument has to be, for the errors above: built-in
   functions cannot run as a task or a coroutine. */
static const char *wanted_function(Value value) {
    return IS_NATIVE(value) ? "a function made with 'fn'" : "a function";
}

static const char whole_number_hint[] =
    "Use math.floor(x) or math.round(x) to get a whole number.";

/* An index or count argument as an int; `role` names it in the error
   ("start", "index", "count"). */
static bool require_index(VM *vm, const char *name, const char *role, Value value, int *out) {
    if (whole_to_int(value, out)) return true;
    char what[128];
    describe_value(vm, value, what, sizeof(what));
    if (!IS_NUMERIC(value)) {
        vm_runtime_error(vm, "%s() needs a number for the %s, but got %s.", name, role, what);
    } else if (numeric_to_int(value, out)) {
        vm_runtime_error_hint(vm, whole_number_hint, "%s() needs a whole number for the %s, but "
                                                     "got %s.", name, role, what);
    } else {
        vm_runtime_error(vm, "%s() got %s for the %s, which is out of range.", name, what, role);
    }
    return false;
}

static bool require_number(VM *vm, const char *name, Value value, double *out) {
    if (!IS_NUMERIC(value)) {
        argument_type_error(vm, name, "a number", value);
        return false;
    }
    *out = AS_NUMBER(value);
    return true;
}

static bool require_string(VM *vm, const char *name, Value value, ObjString **out) {
    if (!IS_STRING(value)) {
        argument_type_error(vm, name, "a string", value);
        return false;
    }
    *out = AS_STRING(value);
    return true;
}

static bool require_array(VM *vm, const char *name, Value value, ObjArray **out) {
    if (!IS_ARRAY(value)) {
        argument_type_error(vm, name, "an array", value);
        return false;
    }
    *out = AS_ARRAY(value);
    return true;
}

static bool require_dict(VM *vm, const char *name, Value value, ObjDict **out) {
    if (!IS_DICT(value)) {
        argument_type_error(vm, name, "a dict", value);
        return false;
    }
    *out = AS_DICT(value);
    return true;
}

/* An enum's dict never changes: the compiler turns Color.Red into its
   number, so the dict must keep agreeing with it. */
static bool require_writable_dict(VM *vm, const char *name, ObjDict *dict) {
    if (!dict->read_only) return true;
    vm_runtime_error(vm, "%s() cannot change an enum.", name);
    return false;
}

static MG_NOINLINE void enum_write_error(VM *vm, Value key) {
    if (IS_STRING(key)) {
        ObjString *name = AS_STRING(key);
        vm_runtime_error_hint(vm, "Enums never change. Use a dict for values that do.",
                              "Cannot set '%.*s' on an enum.", name->length,
                              string_chars(vm, name));
        return;
    }
    vm_runtime_error_hint(vm, "Enums never change. Use a dict for values that do.",
                          "Cannot set a key on an enum.");
}

/* Reports a key a dict cannot store: null or NaN. `name` is the native
   that was called, or NULL for d[key] = value. */
static MG_NOINLINE void dict_key_error(VM *vm, const char *name, Value key) {
    const char *which = IS_NULL(key) ? "null" : "NaN";
    const char *hint = IS_NULL(key)
        ? "null stands for a missing key."
        : "NaN never equals itself, so the key could never be found.";
    if (name) {
        vm_runtime_error_hint(vm, hint, "%s() cannot use %s as a dict key.", name, which);
    } else {
        vm_runtime_error_hint(vm, hint, "A dict key cannot be %s.", which);
    }
}

/* How an error names a value: its type, and the value itself when it is
   short, as in a number (1.5), a string ("id"), null or a Point. It never
   allocates, so it is safe while reporting any error. */
static void describe_value(VM *vm, Value value, char *out, size_t size) {
    if (IS_NULL(value)) {
        snprintf(out, size, "null");
    } else if (IS_BOOL(value)) {
        snprintf(out, size, "a bool (%s)", AS_BOOL(value) ? "true" : "false");
    } else if (IS_NUMERIC(value)) {
        char number[48];
        format_number(number, sizeof(number), AS_NUMBER(value));
        snprintf(out, size, "a number (%s)", number);
    } else if (IS_STRING(value)) {
        ObjString *string = AS_STRING(value);
        if (string->is_rope || !string->chars) {
            snprintf(out, size, "a string");
            return;
        }
        char preview[40];
        int used = 0;
        for (int i = 0; i < string->length && used < 24; i++) {
            unsigned char c = (unsigned char)string->chars[i];
            preview[used++] = (c >= 0x20 && c < 0x7f && c != '"') ? (char)c : '?';
        }
        preview[used] = '\0';
        snprintf(out, size, "a string (\"%s%s\")", preview, string->length > 24 ? "..." : "");
    } else if (IS_INSTANCE(value)) {
        snprintf(out, size, "a %s", AS_INSTANCE(value)->klass->name->chars);
    } else if (IS_STRUCT(value)) {
        snprintf(out, size, "the struct %s", AS_STRUCT_OBJ(value)->name->chars);
    } else if (IS_ARRAY(value)) {
        int count = AS_ARRAY(value)->count;
        snprintf(out, size, "an array (%d item%s)", count, count == 1 ? "" : "s");
    } else if (IS_DICT(value)) {
        int count = AS_DICT(value)->count;
        snprintf(out, size, "a dict (%d key%s)", count, count == 1 ? "" : "s");
    } else if (IS_CLOSURE(value)) {
        ObjFunction *fn = AS_CLOSURE(value)->function;
        if (fn->name) snprintf(out, size, "the function %s", string_chars(vm, fn->name));
        else snprintf(out, size, "a function");
    } else if (IS_NATIVE(value)) {
        snprintf(out, size, "the function %s", AS_NATIVE(value)->name->chars);
    } else if (IS_ERROR_OBJ(value)) {
        ObjError *err = AS_ERROR(value);
        snprintf(out, size, "an error (%s)", err->kind ? err->kind->chars : "Error");
    } else {
        const char *name = value_type_name(value);
        bool vowel = strchr("aeiou", name[0]) != NULL;
        snprintf(out, size, "%s %s", vowel ? "an" : "a", name);
    }
}

/* Operator type errors name the kind of operation and the values that were
   wrong, never the operator or the operand order: the compiler rewrites
   some operations (x / 2 runs as a multiply, a > b as b < a, 1 + x as
   x + 1), so the failing instruction does not know what the source said.
   The error marks the operator in the source instead. Numbers among the
   operands are fine and are not named. */
static MG_NOINLINE void operand_type_error(VM *vm, bool comparison,
                                           Value left, Value right) {
    char first[96], second[96], both[200];
    const Value operands[2] = {left, right};
    int count = 0;
    bool text = false;
    bool null = false;
    for (int i = 0; i < 2; i++) {
        if (IS_NUMERIC(operands[i])) continue;
        if (IS_STRING(operands[i])) text = true;
        if (IS_NULL(operands[i])) null = true;
        describe_value(vm, operands[i], count == 0 ? first : second, sizeof(first));
        count++;
    }
    if (count == 2 && strcmp(first, second) == 0) count = 1;
    /* The same order whichever side each was on. */
    if (count == 2 && strcmp(first, second) > 0) {
        char swap[96];
        memcpy(swap, first, sizeof(swap));
        memcpy(first, second, sizeof(first));
        memcpy(second, swap, sizeof(second));
    }
    if (count == 2) snprintf(both, sizeof(both), "%s and %s", first, second);
    else if (count == 1) snprintf(both, sizeof(both), "%s", first);
    else snprintf(both, sizeof(both), "something else");
    const char *hint = NULL;
    if (null) {
        hint = "null comes from a missing dict key, a variable never given a value, or a "
               "function that returns nothing.";
    } else if (text) {
        hint = comparison ? "A string can only be compared with another string."
                          : "To join text, turn the other value into a string with "
                            "tostring(x).";
    }
    if (comparison) {
        vm_runtime_error_hint(vm, hint, "This comparison needs two numbers or two strings, but "
                                        "got %s.", both);
    } else {
        vm_runtime_error_hint(vm, hint, "Arithmetic needs numbers, but got %s.", both);
    }
}

/* left < right, or left <= right, when they are not two numbers. Returns 1
   or 0, or -1 after an error. */
static MG_NOINLINE int compare_operands(VM *vm, Value left, Value right, bool or_equal) {
    if (IS_STRING(left) && IS_STRING(right)) {
        int order = compare_strings(vm, AS_STRING(left), AS_STRING(right));
        return or_equal ? order <= 0 : order < 0;
    }
    operand_type_error(vm, true, left, right);
    return -1;
}

/* --- Errors raised by the dispatch loop, kept out of it so the loop stays
   small. --- */

/* The name a call error uses for a function: "greet()" or "this function". */
static void function_label(VM *vm, ObjFunction *fn, char *out, size_t size) {
    if (fn && fn->name && fn->name != fn->source_name) {
        snprintf(out, size, "%s()", string_chars(vm, fn->name));
    } else {
        snprintf(out, size, "This function");
    }
}

static MG_NOINLINE void call_arity_error(VM *vm, ObjFunction *fn, int arg_count) {
    char name[96];
    function_label(vm, fn, name, sizeof(name));
    vm_runtime_error_hint(vm,
                          arg_count < fn->arity ? "Pass one value for each parameter." : NULL,
                          "%s takes %d argument%s, but this call passes %d.", name, fn->arity,
                          fn->arity == 1 ? "" : "s", arg_count);
}

static const char *struct_field_names(ObjStruct *klass, char *hint, size_t size);

static MG_NOINLINE void struct_arity_error(VM *vm, ObjStruct *klass, int arg_count) {
    char hint[160];
    vm_runtime_error_hint(vm, struct_field_names(klass, hint, sizeof(hint)),
                          "%s has %d field%s, but this call passes %d value%s.",
                          klass->name->chars, klass->field_count,
                          klass->field_count == 1 ? "" : "s", arg_count,
                          arg_count == 1 ? "" : "s");
}

static MG_NOINLINE void native_arity_error(VM *vm, ObjNative *native, int arg_count) {
    vm_runtime_error(vm, "%s() takes %d argument%s, but this call passes %d.",
                     native->name->chars, native->arity, native->arity == 1 ? "" : "s",
                     arg_count);
}

static MG_NOINLINE void ffi_arity_error(VM *vm, ObjFFI *ffi, int arg_count) {
    vm_runtime_error(vm, "The C function %s takes %d argument%s, but this call passes %d.",
                     ffi->name->chars, ffi->arity, ffi->arity == 1 ? "" : "s", arg_count);
}

static MG_NOINLINE void stack_overflow_error(VM *vm) {
    vm_runtime_error_hint(vm, "A function that calls itself needs a case that stops calling.",
                          "Stack overflow: more than %d calls are running at once.",
                          MAX_CALL_FRAMES);
}

static MG_NOINLINE void call_type_error(VM *vm, Value callee) {
    char what[128];
    describe_value(vm, callee, what, sizeof(what));
    vm_runtime_error_hint(vm, IS_NULL(callee) ? "Check that it was given a function."
                                              : "Only functions and structs can be called.",
                          "Cannot call %s.", what);
}

static MG_NOINLINE void global_call_type_error(VM *vm, ObjString *name, Value callee) {
    char what[128];
    describe_value(vm, callee, what, sizeof(what));
    vm_runtime_error_hint(vm, "Only functions and structs can be called.",
                          "Cannot call '%s': it is %s.", name->chars, what);
}

/* The closest key of `table` to `name`, as a hint, or NULL. */
static const char *closest_table_key(Table *table, ObjString *name, char *out, size_t size) {
    MgSuggestion suggestion;
    mg_suggest_begin(&suggestion, name->chars, name->length);
    for (int i = 0; i < table->capacity; i++) {
        ObjString *key = table->entries[i].key;
        if (key && key != TOMBSTONE_KEY) mg_suggest_offer(&suggestion, key->chars, key->length);
    }
    if (!suggestion.best) return NULL;
    snprintf(out, size, "The closest name is '%.*s'.", suggestion.best_length, suggestion.best);
    return out;
}

static MG_NOINLINE void undefined_global_error(VM *vm, ObjString *name) {
    char hint[160];
    vm_runtime_error_hint(vm, closest_table_key(&vm->globals, name, hint, sizeof(hint)),
                          "Undefined variable '%s'.", name->chars);
}

/* The closest string key of `dict` to `name`, as a hint, or NULL. */
static const char *closest_dict_key(ObjDict *dict, ObjString *name, char *out, size_t size) {
    MgSuggestion suggestion;
    mg_suggest_begin(&suggestion, name->chars, name->length);
    for (int i = 0; i < dict->entry_count; i++) {
        Value key = dict->entries[i].key;
        if (IS_STRING(key) && !AS_STRING(key)->is_rope) {
            mg_suggest_offer(&suggestion, AS_STRING(key)->chars, AS_STRING(key)->length);
        }
    }
    if (!suggestion.best) return NULL;
    snprintf(out, size, "The closest name is '%.*s'.", suggestion.best_length, suggestion.best);
    return out;
}

static MG_NOINLINE void method_missing_error(VM *vm, Value self, ObjString *name) {
    char hint[160];
    const char *suggestion = NULL;
    if (IS_INSTANCE(self)) {
        ObjStruct *klass = AS_INSTANCE(self)->klass;
        suggestion = closest_dict_key(klass->methods, name, hint, sizeof(hint));
        vm_runtime_error_hint(vm, suggestion, "%s has no method '%s'.", klass->name->chars,
                              name->chars);
        return;
    }
    char what[128];
    describe_value(vm, self, what, sizeof(what));
    if (IS_DICT(self)) suggestion = closest_dict_key(AS_DICT(self), name, hint, sizeof(hint));
    vm_runtime_error_hint(vm, suggestion, "There is no function '%s' on %s.", name->chars,
                          what);
}

/* `types` are the MG_LEN types that the call measures. */
static MG_NOINLINE void len_type_error(VM *vm, int types, Value value) {
    switch (types) {
        case MG_LEN_STRING: argument_type_error(vm, "string.len", "a string", value); break;
        case MG_LEN_ARRAY: argument_type_error(vm, "array.len", "an array", value); break;
        case MG_LEN_DICT: argument_type_error(vm, "dict.len", "a dict", value); break;
        default: argument_type_error(vm, "len", "a string, array or dict", value); break;
    }
}

static MG_NOINLINE void negate_type_error(VM *vm, Value value) {
    char what[128];
    describe_value(vm, value, what, sizeof(what));
    vm_runtime_error(vm, "'-' needs a number, but got %s.", what);
}

static MG_NOINLINE void index_type_error(VM *vm, Value index) {
    char what[128];
    describe_value(vm, index, what, sizeof(what));
    vm_runtime_error(vm, "An array index must be a number, but got %s.", what);
}

static MG_NOINLINE void index_range_error(VM *vm, Value index) {
    char what[128];
    describe_value(vm, index, what, sizeof(what));
    double number = AS_NUMBER(index);
    bool fraction = number > 0 && isfinite(number) && number != floor(number);
    vm_runtime_error_hint(vm, fraction ? whole_number_hint
                                       : "Indexes start at 0; setting an index past the end "
                                         "grows the array.",
                          "An array index must be a whole number of 0 or more, but got %s.",
                          what);
}

static MG_NOINLINE void index_set_type_error(VM *vm, Value object) {
    char what[128];
    describe_value(vm, object, what, sizeof(what));
    vm_runtime_error_hint(vm, "Only arrays and dicts can be changed by index.",
                          "Cannot set an index on %s.", what);
}

/* A hint that lists the fields of `klass`, or NULL when it has none. */
static const char *struct_field_names(ObjStruct *klass, char *hint, size_t size) {
    MgNameList names;
    mg_names_begin(&names);
    for (int i = 0; i < klass->field_count; i++) {
        ObjString *field = klass->field_names[i];
        if (field) mg_names_add(&names, field->chars, field->length);
    }
    return mg_names_hint(&names, "field", "fields", hint, size);
}

/* The hint for a field `klass` lacks: the closest field name, or the list
   of its fields. NULL when it has none. */
static const char *struct_field_hint(ObjStruct *klass, ObjString *name, char *hint,
                                     size_t size) {
    MgSuggestion suggestion;
    mg_suggest_begin(&suggestion, name->chars, name->length);
    for (int i = 0; i < klass->field_count; i++) {
        ObjString *field = klass->field_names[i];
        if (field) mg_suggest_offer(&suggestion, field->chars, field->length);
    }
    if (suggestion.best) {
        snprintf(hint, size, "The closest field is '%.*s'.", suggestion.best_length, suggestion.best);
        return hint;
    }
    return struct_field_names(klass, hint, size);
}

static MG_NOINLINE void struct_field_error(VM *vm, ObjStruct *klass, ObjString *name) {
    char hint[160];
    vm_runtime_error_hint(vm, struct_field_hint(klass, name, hint, sizeof(hint)),
                          "%s has no field '%s'.", klass->name->chars, name->chars);
}

static MG_NOINLINE void field_set_type_error(VM *vm, Value object, ObjString *name) {
    char what[128];
    describe_value(vm, object, what, sizeof(what));
    vm_runtime_error_hint(vm, "Only structs and dicts have fields.",
                          "Cannot set the field '%s' on %s.", name->chars, what);
}

/* --- Error values: what a lookup with '?' and the std functions that
   return errors give back instead of stopping. --- */

static Value arity_error_value(VM *vm, const char *name, int min, int max, int got,
                               const char *usage) {
    char takes[48];
    arity_text(min, max, takes, sizeof(takes));
    char hint[160];
    snprintf(hint, sizeof(hint), "Call it as %s.", usage);
    return make_errorf_value(vm, "ArgumentError", hint,
                             "%s() takes %s, but this call passes %d.", name, takes, got);
}

static Value argument_type_value(VM *vm, const char *name, const char *wanted, Value value) {
    char what[128];
    describe_value(vm, value, what, sizeof(what));
    return make_errorf_value(vm, "TypeError", NULL, "%s() needs %s, but got %s.", name, wanted,
                             what);
}

/* An index past either end of a string or array `count` long. */
static MG_NOINLINE Value index_range_value(VM *vm, Value index, int count, bool string) {
    char number[48];
    format_number(number, sizeof(number), AS_NUMBER(index));
    if (isfinite(AS_NUMBER(index)) && AS_NUMBER(index) != floor(AS_NUMBER(index))) {
        return make_errorf_value(vm, "IndexError", whole_number_hint,
                                 "%s index must be a whole number, but got %s.",
                                 string ? "A string" : "An array", number);
    }
    char hint[64];
    if (count == 0) snprintf(hint, sizeof(hint), "The %s is empty.", string ? "string" : "array");
    else if (count == 1) snprintf(hint, sizeof(hint), "The only index is 0.");
    else snprintf(hint, sizeof(hint), "Indexes go from 0 to %d.", count - 1);
    return make_errorf_value(vm, "IndexError", hint, "Index %s is out of range for %s of %d %s%s.",
                             number, string ? "a string" : "an array", count,
                             string ? "character" : "item", count == 1 ? "" : "s");
}

static MG_NOINLINE Value missing_key_value(VM *vm, Value key) {
    const char *hint = "Check with dict.has() first, or use dict.get() with a default.";
    if (IS_STRING(key)) {
        ObjString *text = AS_STRING(key);
        /* string_chars flattens a key built by concatenation, so it is named too. */
        return make_errorf_value(vm, "KeyError", hint, "The dict has no key '%.*s'.",
                                 text->length, string_chars(vm, text));
    }
    size_t length;
    char *text = format_value(key, &length);
    Value error = make_errorf_value(vm, "KeyError", hint, "The dict has no key %s.",
                                    text ? text : "of this kind");
    free(text);
    return error;
}

static MG_NOINLINE Value missing_field_value(VM *vm, ObjStruct *klass, ObjString *name) {
    char hint[160];
    return make_errorf_value(vm, "FieldError", struct_field_hint(klass, name, hint, sizeof(hint)),
                             "%s has no field '%.*s'.", klass->name->chars, name->length,
                             name->chars);
}

static MG_NOINLINE Value no_fields_value(VM *vm, Value object, ObjString *name) {
    char what[128];
    describe_value(vm, object, what, sizeof(what));
    return make_errorf_value(vm, "TypeError", "Fields belong to structs, dicts and errors.",
                             "Cannot read the field '%.*s' of %s.", name->length, name->chars,
                             what);
}

/* The error a failed obj[idx]? gives. */
static MG_NOINLINE Value lookup_error_value(VM *vm, Value obj, Value idx) {
    if (IS_DICT(obj)) return missing_key_value(vm, idx);
    char what[128];
    if (IS_ARRAY(obj) || IS_STRING(obj)) {
        bool string = IS_STRING(obj);
        if (!IS_NUMERIC(idx)) {
            describe_value(vm, idx, what, sizeof(what));
            return make_errorf_value(vm, "TypeError", NULL, "%s index must be a number, but got %s.",
                                     string ? "A string" : "An array", what);
        }
        return index_range_value(vm, idx, string ? AS_STRING(obj)->length : AS_ARRAY(obj)->count,
                                 string);
    }
    describe_value(vm, obj, what, sizeof(what));
    return make_errorf_value(vm, "TypeError", "Only arrays, strings and dicts can be indexed.",
                             "Cannot index %s.", what);
}

/* The error a failed obj.name? gives. */
static MG_NOINLINE Value field_lookup_error_value(VM *vm, Value obj, ObjString *name) {
    if (IS_DICT(obj)) return missing_key_value(vm, OBJ_VAL(name));
    if (IS_INSTANCE(obj)) return missing_field_value(vm, AS_INSTANCE(obj)->klass, name);
    if (IS_NATIVE_HANDLE(obj)) {
        return make_errorf_value(vm, "FieldError", NULL, "%s has no method '%.*s'.",
                                 AS_NATIVE_HANDLE(obj)->type_name->chars, name->length,
                                 name->chars);
    }
    return no_fields_value(vm, obj, name);
}

static MG_NOINLINE void range_bounds_error(VM *vm, Value start, Value end) {
    char what[128];
    describe_value(vm, IS_NUMERIC(start) ? end : start, what, sizeof(what));
    vm_runtime_error(vm, "A range needs a number at each end, but got %s.", what);
}

/* The largest number up to which every whole number exists: past it, adding
   1 does not always give the next one. */
#define MAX_WHOLE 9007199254740991.0

/* A plain range counts by adding 1. An endless range, up to infinity, is
   fine: it is left with break long before the numbers run out. */
static bool range_can_count(double start, double end) {
    return fabs(start) <= MAX_WHOLE && (end <= MAX_WHOLE || end == HUGE_VAL);
}

/* A plain range counts from one before its start, which loses digits of a
   start such as 0.1. For those, FORPREP makes the first test itself: `jump`
   is the jump after it, to the FORLOOP. Returns where the code goes on. */
static MG_NOINLINE Instruction *range_fraction_start(Value *regs, Instruction *jump) {
    Instruction *loop = jump + 1 + GET_sBx(*jump);
    double start = AS_NUMBER(regs[0]);
    double end = AS_NUMBER(regs[1]);
    regs[0] = NUMBER_VAL(start);
    regs[1] = NUMBER_VAL(end);
    bool runs = GET_OPCODE(*loop) == OP_FORLOOP_INC ? start <= end : start < end;
    return runs ? jump + 1 : loop + 1;
}

static MG_NOINLINE void range_size_error(VM *vm, double start, double end) {
    char number[48];
    format_number(number, sizeof(number), fabs(start) <= MAX_WHOLE ? end : start);
    vm_runtime_error_hint(vm, "Past 9007199254740991, adding 1 does not always give the next "
                              "number. A loop without an end is written with 'loop'.",
                          "A range cannot count with the number %s.", number);
}

static MG_NOINLINE void dict_grew_error(VM *vm) {
    vm_runtime_error_hint(vm, "Loop over dict.keys(d) instead, or add the keys after the loop.",
                          "A key was added to a dict while a for loop was going through it.");
}

static MG_NOINLINE void iterate_type_error(VM *vm, Value value) {
    char what[128];
    describe_value(vm, value, what, sizeof(what));
    vm_runtime_error_hint(vm, IS_NUMERIC(value) ? "To count, loop over a range: 'for i in 0..n'."
                                                : NULL,
                          "A for loop needs an array or a dict, but got %s.", what);
}

/* A fused instruction runs two steps, a op b and then that result op c.
   Report the step that fails the way it fails on its own, so fusing never
   changes the message. joins: the first step is a + that joins two
   strings. compares: the second step is a comparison. */
static MG_NOINLINE void fused_operand_type_error(VM *vm, Value a, Value b,
                                                 bool joins, Value c,
                                                 bool compares) {
    if (IS_NUMERIC(a) && IS_NUMERIC(b)) {
        operand_type_error(vm, compares, c, NUMBER_VAL(0));
    } else if (joins && IS_STRING(a) && IS_STRING(b)) {
        operand_type_error(vm, compares, a, c);
    } else {
        operand_type_error(vm, false, a, b);
    }
}

static const char *find_bytes(const char *haystack, int haystack_len,
                              const char *needle, int needle_len) {
    if (needle_len == 0) return haystack;
    if (needle_len > haystack_len) return NULL;
    int last = haystack_len - needle_len;
    for (int i = 0; i <= last; i++) {
        if (haystack[i] == needle[0] &&
            memcmp(haystack + i, needle, (size_t)needle_len) == 0) {
            return haystack + i;
        }
    }
    return NULL;
}

static Value native_assert(VM *vm, int arg_count, Value *args) {
    if (!require_args(vm, "assert", arg_count, 1, -1)) return NULL_VAL;
    if (IS_FALSEY(args[0])) {
        const char *message = "Assertion failed.";
        if (arg_count > 1 && IS_STRING(args[1])) {
            message = string_chars(vm, AS_STRING(args[1]));
        }
        vm_runtime_error(vm, "%s", message);
        return NULL_VAL;
    }
    return args[0];
}

static Value native_error(VM *vm, int arg_count, Value *args) {
    if (arg_count > 0 && IS_ERROR_OBJ(args[0])) {
        /* An error value, as a failing `?` in top-level code passes on:
           stop with its kind, message and hint. */
        ObjError *err = AS_ERROR(args[0]);
        const char *kind = err->kind ? string_chars(vm, err->kind) : "Error";
        const char *hint = err->hint ? string_chars(vm, err->hint) : NULL;
        char *message = mg_format("%s", err->message ? string_chars(vm, err->message) : "");
        char *kind_copy = mg_format("%s", kind);
        char *hint_copy = hint ? mg_format("%s", hint) : NULL;
        report_runtime_error(vm, kind_copy ? kind_copy : "Error", hint_copy, message);
        free(kind_copy);
        free(hint_copy);
        return NULL_VAL;
    }
    const char *message = "error";
    if (arg_count > 0) {
        Value text = value_to_string(vm, args[0]);
        message = string_chars(vm, AS_STRING(text));
    }
    vm_runtime_error(vm, "%s", message);
    return NULL_VAL;
}

static Value native_input(VM *vm, int arg_count, Value *args) {
    if (!require_args(vm, "input", arg_count, 0, 1)) return NULL_VAL;
    if (arg_count == 1) {
        print_value(args[0]);
        fflush(stdout);
    }

    size_t capacity = 128;
    size_t length = 0;
    char *buffer = (char *)malloc(capacity);
    if (!buffer) {
        vm_runtime_error(vm, "Out of memory reading input.");
        return NULL_VAL;
    }
    int ch;
    while ((ch = fgetc(stdin)) != EOF && ch != '\n') {
        if (length + 1 >= capacity) {
            if (capacity > (size_t)INT32_MAX / 2) {
                free(buffer);
                vm_runtime_error(vm, "Input line is too large.");
                return NULL_VAL;
            }
            capacity *= 2;
            char *grown = (char *)realloc(buffer, capacity);
            if (!grown) {
                free(buffer);
                vm_runtime_error(vm, "Out of memory reading input.");
                return NULL_VAL;
            }
            buffer = grown;
        }
        buffer[length++] = (char)ch;
    }
    if (ch == EOF && ferror(stdin)) {
        free(buffer);
        vm_runtime_error(vm, "Could not read input.");
        return NULL_VAL;
    }
    if (ch == EOF && length == 0) {
        free(buffer);
        return NULL_VAL;
    }
    if (length > 0 && buffer[length - 1] == '\r') length--;
    buffer[length] = '\0';
    return OBJ_VAL(take_text(vm, buffer, (int)length));
}

static Value native_io_write(VM *vm, int arg_count, Value *args) {
    (void)vm;
    for (int i = 0; i < arg_count; i++) {
        print_value(args[i]);
    }
    fflush(stdout);
    return NULL_VAL;
}

static Value native_math_abs(VM *vm, int arg_count, Value *args) {
    double x;
    if (!require_args(vm, "math.abs", arg_count, 1, 1) ||
        !require_number(vm, "math.abs", args[0], &x)) return NULL_VAL;
    return NUMBER_AUTO_VAL(fabs(x));
}

static Value native_math_floor(VM *vm, int arg_count, Value *args) {
    double x;
    if (!require_args(vm, "math.floor", arg_count, 1, 1) ||
        !require_number(vm, "math.floor", args[0], &x)) return NULL_VAL;
    return NUMBER_AUTO_VAL(floor(x));
}

static Value native_math_ceil(VM *vm, int arg_count, Value *args) {
    double x;
    if (!require_args(vm, "math.ceil", arg_count, 1, 1) ||
        !require_number(vm, "math.ceil", args[0], &x)) return NULL_VAL;
    return NUMBER_AUTO_VAL(ceil(x));
}

static Value native_math_sqrt(VM *vm, int arg_count, Value *args) {
    double x;
    if (!require_args(vm, "math.sqrt", arg_count, 1, 1) ||
        !require_number(vm, "math.sqrt", args[0], &x)) return NULL_VAL;
    return NUMBER_VAL(sqrt(x));
}

static Value native_math_sin(VM *vm, int arg_count, Value *args) {
    double x;
    if (!require_args(vm, "math.sin", arg_count, 1, 1) ||
        !require_number(vm, "math.sin", args[0], &x)) return NULL_VAL;
    return NUMBER_VAL(sin(x));
}

static Value native_math_cos(VM *vm, int arg_count, Value *args) {
    double x;
    if (!require_args(vm, "math.cos", arg_count, 1, 1) ||
        !require_number(vm, "math.cos", args[0], &x)) return NULL_VAL;
    return NUMBER_VAL(cos(x));
}

static Value native_math_tan(VM *vm, int arg_count, Value *args) {
    double x;
    if (!require_args(vm, "math.tan", arg_count, 1, 1) ||
        !require_number(vm, "math.tan", args[0], &x)) return NULL_VAL;
    return NUMBER_VAL(tan(x));
}

static Value native_math_asin(VM *vm, int arg_count, Value *args) {
    double x;
    if (!require_args(vm, "math.asin", arg_count, 1, 1) ||
        !require_number(vm, "math.asin", args[0], &x)) return NULL_VAL;
    return NUMBER_VAL(asin(x));
}

static Value native_math_acos(VM *vm, int arg_count, Value *args) {
    double x;
    if (!require_args(vm, "math.acos", arg_count, 1, 1) ||
        !require_number(vm, "math.acos", args[0], &x)) return NULL_VAL;
    return NUMBER_VAL(acos(x));
}

static Value native_math_atan(VM *vm, int arg_count, Value *args) {
    double x;
    if (!require_args(vm, "math.atan", arg_count, 1, 1) ||
        !require_number(vm, "math.atan", args[0], &x)) return NULL_VAL;
    return NUMBER_VAL(atan(x));
}

static Value native_math_atan2(VM *vm, int arg_count, Value *args) {
    double y, x;
    if (!require_args(vm, "math.atan2", arg_count, 2, 2) ||
        !require_number(vm, "math.atan2", args[0], &y) ||
        !require_number(vm, "math.atan2", args[1], &x)) return NULL_VAL;
    return NUMBER_VAL(atan2(y, x));
}

static Value native_math_pow(VM *vm, int arg_count, Value *args) {
    double a, b;
    if (!require_args(vm, "math.pow", arg_count, 2, 2) ||
        !require_number(vm, "math.pow", args[0], &a) ||
        !require_number(vm, "math.pow", args[1], &b)) return NULL_VAL;
    return NUMBER_AUTO_VAL(pow(a, b));
}

static Value native_math_min(VM *vm, int arg_count, Value *args) {
    if (!require_args(vm, "math.min", arg_count, 1, -1)) return NULL_VAL;
    double best;
    if (!require_number(vm, "math.min", args[0], &best)) return NULL_VAL;
    for (int i = 1; i < arg_count; i++) {
        double x;
        if (!require_number(vm, "math.min", args[i], &x)) return NULL_VAL;
        if (x < best) best = x;
    }
    return NUMBER_AUTO_VAL(best);
}

static Value native_math_max(VM *vm, int arg_count, Value *args) {
    if (!require_args(vm, "math.max", arg_count, 1, -1)) return NULL_VAL;
    double best;
    if (!require_number(vm, "math.max", args[0], &best)) return NULL_VAL;
    for (int i = 1; i < arg_count; i++) {
        double x;
        if (!require_number(vm, "math.max", args[i], &x)) return NULL_VAL;
        if (x > best) best = x;
    }
    return NUMBER_AUTO_VAL(best);
}

/* math.random is xoshiro256** 1.0 (Blackman and Vigna), seeded through
   SplitMix64. Each VM has its own state, so a seed gives the same sequence on
   every platform and VMs never share or disturb each other's sequence. A VM
   starts as if seeded with MG_DEFAULT_RANDOM_SEED. */
#define MG_DEFAULT_RANDOM_SEED 0

static uint64_t splitmix64_next(uint64_t *x) {
    uint64_t z = (*x += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static void random_seed_state(VM *vm, uint64_t seed) {
    for (int i = 0; i < 4; i++) vm->random_state[i] = splitmix64_next(&seed);
}

static inline uint64_t rotl64(uint64_t x, int k) {
    return (x << k) | (x >> (64 - k));
}

static uint64_t random_next(VM *vm) {
    uint64_t *s = vm->random_state;
    uint64_t result = rotl64(s[1] * 5, 7) * 9;
    uint64_t t = s[1] << 17;
    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = rotl64(s[3], 45);
    return result;
}

/* A seed number as 64 bits: a whole number in the int64 range by its value,
   anything else (fractions, infinities, NaN) by its bit pattern. */
static uint64_t random_seed_bits(double seed) {
    if (seed == 0.0) return 0;  /* 0 and -0 */
    if (isnan(seed)) return 0x7FF8000000000000ULL;
    if (seed == floor(seed) && fabs(seed) < 9223372036854775808.0) {
        return (uint64_t)(int64_t)seed;
    }
    uint64_t bits;
    memcpy(&bits, &seed, sizeof(bits));
    return bits;
}

static Value native_math_random(VM *vm, int arg_count, Value *args) {
    if (!require_args(vm, "math.random", arg_count, 0, 2)) return NULL_VAL;
    /* The top 53 bits give a fraction in [0, 1) with every double step. */
    double r = (double)(random_next(vm) >> 11) * (1.0 / 9007199254740992.0);
    if (arg_count == 0) return NUMBER_VAL(r);
    double hi;
    if (!require_number(vm, "math.random", args[arg_count - 1], &hi)) return NULL_VAL;
    double lo = 1.0;
    if (arg_count == 2 && !require_number(vm, "math.random", args[0], &lo)) return NULL_VAL;
    /* NaN and the infinities are not whole either. */
    for (int i = 0; i < arg_count; i++) {
        double bound = AS_NUMBER(args[i]);
        if (bound == floor(bound) && isfinite(bound)) continue;
        char what[128];
        describe_value(vm, args[i], what, sizeof(what));
        vm_runtime_error_hint(vm, "For a fraction, use math.random() without bounds, which gives "
                                  "a number from 0 up to 1.",
                              "math.random() needs whole numbers for its bounds, but got %s.",
                              what);
        return NULL_VAL;
    }
    if (hi < lo) {
        vm_runtime_error(vm, "math.random() needs the upper bound to be at least the lower "
                             "bound.");
        return NULL_VAL;
    }
    if (!isfinite(hi - lo)) {
        vm_runtime_error(vm, "math.random() got bounds that are too far apart.");
        return NULL_VAL;
    }
    return NUMBER_AUTO_VAL(floor(r * (hi - lo + 1.0)) + lo);
}

static Value native_math_randomseed(VM *vm, int arg_count, Value *args) {
    double seed;
    if (!require_args(vm, "math.randomseed", arg_count, 1, 1) ||
        !require_number(vm, "math.randomseed", args[0], &seed)) return NULL_VAL;
    random_seed_state(vm, random_seed_bits(seed));
    return NULL_VAL;
}

static Value native_math_round(VM *vm, int arg_count, Value *args) {
    double x;
    if (!require_args(vm, "math.round", arg_count, 1, 1) ||
        !require_number(vm, "math.round", args[0], &x)) return NULL_VAL;
    return NUMBER_AUTO_VAL(round(x));
}

static Value native_math_clamp(VM *vm, int arg_count, Value *args) {
    double x, lo, hi;
    if (!require_args(vm, "math.clamp", arg_count, 3, 3) ||
        !require_number(vm, "math.clamp", args[0], &x) ||
        !require_number(vm, "math.clamp", args[1], &lo) ||
        !require_number(vm, "math.clamp", args[2], &hi)) return NULL_VAL;
    if (hi < lo) {
        vm_runtime_error(vm, "math.clamp() needs max to be at least min.");
        return NULL_VAL;
    }
    if (x < lo) x = lo;
    if (x > hi) x = hi;
    return NUMBER_AUTO_VAL(x);
}

/* bit: operations on the unsigned 32-bit pattern of whole numbers. */

/* The 32-bit pattern of a whole number, taken modulo 2^32, so -1 is
   0xFFFFFFFF. Anything else is an error that names the function. */
static bool require_bits(VM *vm, const char *name, Value value, uint32_t *out) {
    if (!IS_NUMERIC(value) || !isfinite(AS_NUMBER(value)) ||
        trunc(AS_NUMBER(value)) != AS_NUMBER(value)) {
        argument_type_error(vm, name, "whole numbers", value);
        return false;
    }
    double x = AS_NUMBER(value);
    double wrapped = fmod(x, 4294967296.0);
    if (wrapped < 0) wrapped += 4294967296.0;
    *out = (uint32_t)wrapped;
    return true;
}

/* A shift count: a whole number, where a negative one shifts the other way
   and one of 32 or more shifts every bit out. */
static bool require_shift(VM *vm, const char *name, Value value, int *out) {
    if (!IS_NUMERIC(value) || !isfinite(AS_NUMBER(value)) ||
        trunc(AS_NUMBER(value)) != AS_NUMBER(value)) {
        argument_type_error(vm, name, "a whole number of bits to shift", value);
        return false;
    }
    double n = AS_NUMBER(value);
    *out = n > 32 ? 32 : n < -32 ? -32 : (int)n;
    return true;
}

static Value bit_result(uint32_t bits) {
    return NUMBER_AUTO_VAL((double)bits);
}

static uint32_t bit_shift_left(uint32_t x, int n) {
    return n >= 32 ? 0 : x << n;
}

static uint32_t bit_shift_right(uint32_t x, int n) {
    return n >= 32 ? 0 : x >> n;
}

/* Shifts right, copying the top bit (the sign of x as a signed 32-bit
   number) into the bits that come in. */
static uint32_t bit_shift_right_signed(uint32_t x, int n) {
    if (n >= 32) n = 31;
    return (x & 0x80000000u) ? ~((~x) >> n) : x >> n;
}

static Value bit_fold(VM *vm, const char *name, int arg_count, Value *args, int op) {
    if (!require_args(vm, name, arg_count, 1, -1)) return NULL_VAL;
    uint32_t result = op == 0 ? 0xFFFFFFFFu : 0u;
    for (int i = 0; i < arg_count; i++) {
        uint32_t bits;
        if (!require_bits(vm, name, args[i], &bits)) return NULL_VAL;
        if (op == 0) result &= bits;
        else if (op == 1) result |= bits;
        else result ^= bits;
    }
    return bit_result(result);
}

static Value native_bit_band(VM *vm, int arg_count, Value *args) {
    return bit_fold(vm, "bit.band", arg_count, args, 0);
}

static Value native_bit_bor(VM *vm, int arg_count, Value *args) {
    return bit_fold(vm, "bit.bor", arg_count, args, 1);
}

static Value native_bit_bxor(VM *vm, int arg_count, Value *args) {
    return bit_fold(vm, "bit.bxor", arg_count, args, 2);
}

static Value native_bit_bnot(VM *vm, int arg_count, Value *args) {
    uint32_t bits;
    if (!require_args(vm, "bit.bnot", arg_count, 1, 1) ||
        !require_bits(vm, "bit.bnot", args[0], &bits)) return NULL_VAL;
    return bit_result(~bits);
}

static Value native_bit_lshift(VM *vm, int arg_count, Value *args) {
    uint32_t bits;
    int n;
    if (!require_args(vm, "bit.lshift", arg_count, 2, 2) ||
        !require_bits(vm, "bit.lshift", args[0], &bits) ||
        !require_shift(vm, "bit.lshift", args[1], &n)) return NULL_VAL;
    return bit_result(n >= 0 ? bit_shift_left(bits, n) : bit_shift_right(bits, -n));
}

static Value native_bit_rshift(VM *vm, int arg_count, Value *args) {
    uint32_t bits;
    int n;
    if (!require_args(vm, "bit.rshift", arg_count, 2, 2) ||
        !require_bits(vm, "bit.rshift", args[0], &bits) ||
        !require_shift(vm, "bit.rshift", args[1], &n)) return NULL_VAL;
    return bit_result(n >= 0 ? bit_shift_right(bits, n) : bit_shift_left(bits, -n));
}

static Value native_bit_arshift(VM *vm, int arg_count, Value *args) {
    uint32_t bits;
    int n;
    if (!require_args(vm, "bit.arshift", arg_count, 2, 2) ||
        !require_bits(vm, "bit.arshift", args[0], &bits) ||
        !require_shift(vm, "bit.arshift", args[1], &n)) return NULL_VAL;
    return bit_result(n >= 0 ? bit_shift_right_signed(bits, n) : bit_shift_left(bits, -n));
}

static Value native_string_len(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    if (!require_args(vm, "string.len", arg_count, 1, 1) ||
        !require_string(vm, "string.len", args[0], &s)) return NULL_VAL;
    return INT_VAL(s->length);
}

static Value native_string_lower(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    if (!require_args(vm, "string.lower", arg_count, 1, 1) ||
        !require_string(vm, "string.lower", args[0], &s)) return NULL_VAL;
    const char *chars = string_chars(vm, s);
    char *out = (char *)malloc((size_t)s->length + 1);
    if (!out) {
        vm_runtime_error(vm, "string.lower() ran out of memory.");
        return NULL_VAL;
    }
    for (int i = 0; i < s->length; i++) out[i] = (char)tolower((unsigned char)chars[i]);
    out[s->length] = '\0';
    return OBJ_VAL(take_string(vm, out, s->length));
}

static Value native_string_upper(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    if (!require_args(vm, "string.upper", arg_count, 1, 1) ||
        !require_string(vm, "string.upper", args[0], &s)) return NULL_VAL;
    const char *chars = string_chars(vm, s);
    char *out = (char *)malloc((size_t)s->length + 1);
    if (!out) {
        vm_runtime_error(vm, "string.upper() ran out of memory.");
        return NULL_VAL;
    }
    for (int i = 0; i < s->length; i++) out[i] = (char)toupper((unsigned char)chars[i]);
    out[s->length] = '\0';
    return OBJ_VAL(take_string(vm, out, s->length));
}

static Value native_string_sub(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    if (!require_args(vm, "string.sub", arg_count, 2, 3) ||
        !require_string(vm, "string.sub", args[0], &s)) return NULL_VAL;
    int start;
    int end = s->length;
    if (!require_index(vm, "string.sub", "start", args[1], &start) ||
        (arg_count == 3 && !require_index(vm, "string.sub", "end", args[2], &end))) {
        return NULL_VAL;
    }
    if (start < 0) start = s->length + start + 1;
    if (end < 0) end = s->length + end + 1;
    if (start < 1) start = 1;
    if (end > s->length) end = s->length;
    if (start > end) return OBJ_VAL(copy_string(vm, "", 0));
    const char *chars = string_chars(vm, s);
    return OBJ_VAL(copy_string(vm, chars + start - 1, end - start + 1));
}

static Value native_string_find(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    ObjString *needle;
    if (!require_args(vm, "string.find", arg_count, 2, 3) ||
        !require_string(vm, "string.find", args[0], &s) ||
        !require_string(vm, "string.find", args[1], &needle)) return NULL_VAL;
    int start = 1;
    if (arg_count == 3) {
        if (!require_index(vm, "string.find", "start", args[2], &start)) return NULL_VAL;
        if (start < 0) start = s->length + start + 1;
    }
    if (start < 1) start = 1;
    if (start > s->length && start - 1 > s->length) return NULL_VAL;
    const char *chars = string_chars(vm, s);
    const char *needle_chars = string_chars(vm, needle);
    const char *found = find_bytes(chars + start - 1, s->length - start + 1,
                                   needle_chars, needle->length);
    if (!found) return NULL_VAL;
    return INT_VAL((int)(found - chars) + 1);
}

static Value native_string_trim(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    if (!require_args(vm, "string.trim", arg_count, 1, 1) ||
        !require_string(vm, "string.trim", args[0], &s)) return NULL_VAL;
    const char *chars = string_chars(vm, s);
    int start = 0;
    int end = s->length;
    while (start < end && isspace((unsigned char)chars[start])) start++;
    while (end > start && isspace((unsigned char)chars[end - 1])) end--;
    return OBJ_VAL(copy_string(vm, chars + start, end - start));
}

static Value native_string_byte(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    if (!require_args(vm, "string.byte", arg_count, 1, 2) ||
        !require_string(vm, "string.byte", args[0], &s)) return NULL_VAL;
    int index = 1;
    if (arg_count == 2) {
        if (!require_index(vm, "string.byte", "index", args[1], &index)) return NULL_VAL;
        if (index < 0) index = s->length + index + 1;
    }
    if (index < 1 || index > s->length) return NULL_VAL;
    return INT_VAL((unsigned char)*string_byte_at(vm, s, index - 1));
}

static Value native_string_char(VM *vm, int arg_count, Value *args) {
    if (!require_args(vm, "string.char", arg_count, 1, -1)) return NULL_VAL;
    char *out = (char *)malloc((size_t)arg_count + 1);
    if (!out) {
        vm_runtime_error(vm, "string.char() ran out of memory.");
        return NULL_VAL;
    }
    for (int i = 0; i < arg_count; i++) {
        int byte;
        if (!whole_to_int(args[i], &byte) || byte < 0 || byte > 255) {
            free(out);
            argument_type_error(vm, "string.char", "whole numbers from 0 to 255", args[i]);
            return NULL_VAL;
        }
        out[i] = (char)byte;
    }
    out[arg_count] = '\0';
    return OBJ_VAL(take_string(vm, out, arg_count));
}

static Value native_string_split(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    ObjString *delim;
    if (!require_args(vm, "string.split", arg_count, 2, 2) ||
        !require_string(vm, "string.split", args[0], &s) ||
        !require_string(vm, "string.split", args[1], &delim)) return NULL_VAL;
    const char *chars = string_chars(vm, s);
    const char *delim_chars = string_chars(vm, delim);
    ObjArray *array = new_array(vm);
    vm_push(vm, OBJ_VAL(array));

    if (delim->length == 0) {
        for (int i = 0; i < s->length; i++) {
            array_push(vm, array, OBJ_VAL(copy_string(vm, chars + i, 1)));
        }
    } else {
        const char *cursor = chars;
        int remaining = s->length;
        for (;;) {
            const char *match = find_bytes(cursor, remaining, delim_chars, delim->length);
            if (!match) break;
            array_push(vm, array, OBJ_VAL(copy_string(vm, cursor, (int)(match - cursor))));
            remaining -= (int)((match - cursor) + delim->length);
            cursor = match + delim->length;
        }
        array_push(vm, array, OBJ_VAL(copy_string(vm, cursor, remaining)));
    }

    Value result = vm_pop(vm);
    return result;
}

static Value native_string_contains(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    ObjString *needle;
    if (!require_args(vm, "string.contains", arg_count, 2, 2) ||
        !require_string(vm, "string.contains", args[0], &s) ||
        !require_string(vm, "string.contains", args[1], &needle)) return NULL_VAL;
    return BOOL_VAL(find_bytes(string_chars(vm, s), s->length,
                               string_chars(vm, needle), needle->length) != NULL);
}

static Value native_string_starts_with(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    ObjString *prefix;
    if (!require_args(vm, "string.starts_with", arg_count, 2, 2) ||
        !require_string(vm, "string.starts_with", args[0], &s) ||
        !require_string(vm, "string.starts_with", args[1], &prefix)) return NULL_VAL;
    if (prefix->length > s->length) return FALSE_VAL;
    return BOOL_VAL(memcmp(string_chars(vm, s), string_chars(vm, prefix), (size_t)prefix->length) == 0);
}

static Value native_string_ends_with(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    ObjString *suffix;
    if (!require_args(vm, "string.ends_with", arg_count, 2, 2) ||
        !require_string(vm, "string.ends_with", args[0], &s) ||
        !require_string(vm, "string.ends_with", args[1], &suffix)) return NULL_VAL;
    if (suffix->length > s->length) return FALSE_VAL;
    const char *chars = string_chars(vm, s);
    return BOOL_VAL(memcmp(chars + s->length - suffix->length,
                           string_chars(vm, suffix), (size_t)suffix->length) == 0);
}

static Value native_string_repeat(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    if (!require_args(vm, "string.repeat", arg_count, 2, 2) ||
        !require_string(vm, "string.repeat", args[0], &s)) return NULL_VAL;
    int count;
    if (!require_index(vm, "string.repeat", "count", args[1], &count)) return NULL_VAL;
    if (count <= 0 || s->length == 0) return OBJ_VAL(copy_string(vm, "", 0));
    if (s->length > INT32_MAX / count) {
        vm_runtime_error(vm, "string.repeat() would make a string over 2 GB.");
        return NULL_VAL;
    }
    int len = s->length * count;
    if (memory_limit_refuses(vm, (size_t)len + 1)) return NULL_VAL;
    char *out = (char *)malloc((size_t)len + 1);
    if (!out) {
        vm_runtime_error(vm, "string.repeat() ran out of memory.");
        return NULL_VAL;
    }
    const char *chars = string_chars(vm, s);
    for (int i = 0; i < count; i++) {
        memcpy(out + i * s->length, chars, (size_t)s->length);
    }
    out[len] = '\0';
    return OBJ_VAL(take_text(vm, out, len));
}

static Value native_string_reverse(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    if (!require_args(vm, "string.reverse", arg_count, 1, 1) ||
        !require_string(vm, "string.reverse", args[0], &s)) return NULL_VAL;
    char *out = (char *)malloc((size_t)s->length + 1);
    if (!out) {
        vm_runtime_error(vm, "string.reverse() ran out of memory.");
        return NULL_VAL;
    }
    const char *chars = string_chars(vm, s);
    for (int i = 0; i < s->length; i++) {
        out[i] = chars[s->length - i - 1];
    }
    out[s->length] = '\0';
    return OBJ_VAL(take_string(vm, out, s->length));
}

static Value native_string_replace(VM *vm, int arg_count, Value *args) {
    ObjString *s;
    ObjString *needle;
    ObjString *replacement;
    if (!require_args(vm, "string.replace", arg_count, 3, 3) ||
        !require_string(vm, "string.replace", args[0], &s) ||
        !require_string(vm, "string.replace", args[1], &needle) ||
        !require_string(vm, "string.replace", args[2], &replacement)) return NULL_VAL;
    if (needle->length == 0) return args[0];

    const char *chars = string_chars(vm, s);
    const char *needle_chars = string_chars(vm, needle);
    const char *repl_chars = string_chars(vm, replacement);
    int count = 0;
    const char *cursor = chars;
    int remaining = s->length;
    const char *match;
    while ((match = find_bytes(cursor, remaining, needle_chars, needle->length)) != NULL) {
        count++;
        int consumed = (int)(match - cursor) + needle->length;
        cursor += consumed;
        remaining -= consumed;
    }
    if (count == 0) return args[0];

    int64_t result_length = (int64_t)s->length +
        (int64_t)count * (replacement->length - needle->length);
    if (result_length < 0 || result_length > INT32_MAX) {
        vm_runtime_error(vm, "string.replace() would make a string over 2 GB.");
        return NULL_VAL;
    }
    int len = (int)result_length;
    if (memory_limit_refuses(vm, (size_t)len + 1)) return NULL_VAL;
    char *out = (char *)malloc((size_t)len + 1);
    if (!out) {
        vm_runtime_error(vm, "string.replace() ran out of memory.");
        return NULL_VAL;
    }

    cursor = chars;
    remaining = s->length;
    int written = 0;
    while ((match = find_bytes(cursor, remaining, needle_chars, needle->length)) != NULL) {
        int before = (int)(match - cursor);
        memcpy(out + written, cursor, (size_t)before);
        written += before;
        memcpy(out + written, repl_chars, (size_t)replacement->length);
        written += replacement->length;
        int consumed = before + needle->length;
        cursor += consumed;
        remaining -= consumed;
    }
    memcpy(out + written, cursor, (size_t)remaining);
    written += remaining;
    out[written] = '\0';
    return OBJ_VAL(take_text(vm, out, written));
}

static Value native_string_at(VM *vm, int arg_count, Value *args) {
    if (arg_count != 2) {
        return arity_error_value(vm, "string.at", 2, 2, arg_count, "string.at(text, index)");
    }
    if (!IS_STRING(args[0])) return argument_type_value(vm, "string.at", "a string", args[0]);
    if (!IS_NUMERIC(args[1])) {
        return argument_type_value(vm, "string.at", "a number for the index", args[1]);
    }
    ObjString *s = AS_STRING(args[0]);
    int index;
    if (!whole_to_int(args[1], &index)) return index_range_value(vm, args[1], s->length, true);
    if (index < 0) index = s->length + index;
    if (index < 0 || index >= s->length) return index_range_value(vm, args[1], s->length, true);
    return OBJ_VAL(copy_string(vm, string_byte_at(vm, s, index), 1));
}

static Value native_array_new(VM *vm, int arg_count, Value *args) {
    (void)args;
    if (!require_args(vm, "array.new", arg_count, 0, 0)) return NULL_VAL;
    return OBJ_VAL(new_array(vm));
}

static Value native_array_len(VM *vm, int arg_count, Value *args) {
    ObjArray *array;
    if (!require_args(vm, "array.len", arg_count, 1, 1) ||
        !require_array(vm, "array.len", args[0], &array)) return NULL_VAL;
    return INT_VAL(array->count);
}

static Value native_array_pop(VM *vm, int arg_count, Value *args) {
    ObjArray *array;
    if (!require_args(vm, "array.pop", arg_count, 1, 1) ||
        !require_array(vm, "array.pop", args[0], &array)) return NULL_VAL;
    if (array->count == 0) return NULL_VAL;
    Value value = array->items[--array->count];
    array->items[array->count] = NULL_VAL;
    return value;
}

static Value native_array_insert(VM *vm, int arg_count, Value *args) {
    ObjArray *array;
    if (!require_args(vm, "array.insert", arg_count, 2, 3) ||
        !require_array(vm, "array.insert", args[0], &array)) return NULL_VAL;

    if (array->count == INT_MAX) {
        vm_runtime_error(vm, "array.insert() cannot grow an array past 2147483647 items.");
        return NULL_VAL;
    }
    int append_index = array->count + 1;
    int index = append_index;
    Value value = args[1];
    if (arg_count == 3) {
        if (!require_index(vm, "array.insert", "index", args[1], &index)) return NULL_VAL;
        value = args[2];
    }
    if (index < 1) index = 1;
    if (index > append_index) index = append_index;
    array_push(vm, array, NULL_VAL);
    if (index != append_index) gc_slots_moved(vm, (Obj *)array);
    for (int i = array->count - 1; i > index - 1; i--) {
        array->items[i] = array->items[i - 1];
    }
    array->items[index - 1] = value;
    gc_write_barrier_slot(vm, (Obj *)array, array->count, index - 1, value);
    return NULL_VAL;
}

static Value native_array_remove(VM *vm, int arg_count, Value *args) {
    ObjArray *array;
    if (!require_args(vm, "array.remove", arg_count, 1, 2) ||
        !require_array(vm, "array.remove", args[0], &array)) return NULL_VAL;
    if (array->count == 0) return NULL_VAL;
    int index = array->count;
    if (arg_count == 2) {
        if (!require_index(vm, "array.remove", "index", args[1], &index)) return NULL_VAL;
    }
    if (index < 1 || index > array->count) return NULL_VAL;
    Value value = array->items[index - 1];
    if (index != array->count) gc_slots_moved(vm, (Obj *)array);
    for (int i = index - 1; i < array->count - 1; i++) {
        array->items[i] = array->items[i + 1];
    }
    array->items[--array->count] = NULL_VAL;
    return value;
}

static Value native_array_get(VM *vm, int arg_count, Value *args) {
    if (arg_count != 2) {
        return arity_error_value(vm, "array.get", 2, 2, arg_count, "array.get(items, index)");
    }
    if (!IS_ARRAY(args[0])) return argument_type_value(vm, "array.get", "an array", args[0]);
    if (!IS_NUMERIC(args[1])) {
        return argument_type_value(vm, "array.get", "a number for the index", args[1]);
    }
    ObjArray *array = AS_ARRAY(args[0]);
    int index;
    if (!whole_to_int(args[1], &index)) {
        return index_range_value(vm, args[1], array->count, false);
    }
    if (index < 0) index = array->count + index;
    if (index < 0 || index >= array->count) {
        return index_range_value(vm, args[1], array->count, false);
    }
    return array->items[index];
}

static Value native_array_clear(VM *vm, int arg_count, Value *args) {
    ObjArray *array;
    if (!require_args(vm, "array.clear", arg_count, 1, 1) ||
        !require_array(vm, "array.clear", args[0], &array)) return NULL_VAL;
    for (int i = 0; i < array->count; i++) {
        array->items[i] = NULL_VAL;
    }
    array->count = 0;
    return NULL_VAL;
}

static Value native_array_contains(VM *vm, int arg_count, Value *args) {
    ObjArray *array;
    if (!require_args(vm, "array.contains", arg_count, 2, 2) ||
        !require_array(vm, "array.contains", args[0], &array)) return NULL_VAL;
    for (int i = 0; i < array->count; i++) {
        if (values_equal(array->items[i], args[1])) return TRUE_VAL;
    }
    return FALSE_VAL;
}

static Value native_array_index_of(VM *vm, int arg_count, Value *args) {
    ObjArray *array;
    if (!require_args(vm, "array.index_of", arg_count, 2, 2) ||
        !require_array(vm, "array.index_of", args[0], &array)) return NULL_VAL;
    for (int i = 0; i < array->count; i++) {
        if (values_equal(array->items[i], args[1])) return INT_VAL(i);
    }
    return NULL_VAL;
}

static Value native_array_first(VM *vm, int arg_count, Value *args) {
    ObjArray *array;
    if (!require_args(vm, "array.first", arg_count, 1, 1) ||
        !require_array(vm, "array.first", args[0], &array)) return NULL_VAL;
    return array->count > 0 ? array->items[0] : NULL_VAL;
}

static Value native_array_last(VM *vm, int arg_count, Value *args) {
    ObjArray *array;
    if (!require_args(vm, "array.last", arg_count, 1, 1) ||
        !require_array(vm, "array.last", args[0], &array)) return NULL_VAL;
    return array->count > 0 ? array->items[array->count - 1] : NULL_VAL;
}

static Value native_array_extend(VM *vm, int arg_count, Value *args) {
    ObjArray *array;
    ObjArray *other;
    if (!require_args(vm, "array.extend", arg_count, 2, 2) ||
        !require_array(vm, "array.extend", args[0], &array) ||
        !require_array(vm, "array.extend", args[1], &other)) return NULL_VAL;
    int source_count = other->count;
    if (memory_limit_refuses(vm, sizeof(Value) * (size_t)source_count)) {
        return NULL_VAL;
    }
    for (int i = 0; i < source_count; i++) {
        array_push(vm, array, other->items[i]);
    }
    return args[0];
}

typedef struct {
    VM *vm;
    enum { SORT_NUMBERS, SORT_STRINGS, SORT_BY_CALL } by;
    Value before;    /* the function for SORT_BY_CALL */
    bool failed;     /* a call of it failed, with the error set */
} Sort;

static bool sort_before(Sort *sort, Value a, Value b) {
    if (sort->by == SORT_NUMBERS) {
        double x = AS_NUMBER(a);
        double y = AS_NUMBER(b);
        return x < y || (y != y && x == x);  /* nan goes last */
    }
    if (sort->by == SORT_STRINGS) {
        return compare_strings(sort->vm, AS_STRING(a), AS_STRING(b)) < 0;
    }
    if (sort->failed) return false;
    Value args[2] = {a, b};
    Value result = NULL_VAL;
    if (vm_call(sort->vm, sort->before, 2, args, &result, 1, NULL) != INTERPRET_OK) {
        sort->failed = true;
        return false;
    }
    if (!IS_BOOL(result)) {
        char what[128];
        describe_value(sort->vm, result, what, sizeof(what));
        vm_runtime_error_hint(sort->vm, "It is called with two items and returns true when the "
                                        "first one goes before the second.",
                              "The function given to array.sort() must return true or false, but "
                              "it returned %s.", what);
        sort->failed = true;
        return false;
    }
    return AS_BOOL(result);
}

/* A stable merge sort. While the function runs, every item is in `items` or
   `scratch`, where the caller has rooted it. */
static void sort_values(Sort *sort, Value *items, Value *scratch, size_t count) {
    const size_t run = 8;
    for (size_t start = 0; start < count; start += run) {
        size_t end = start + run < count ? start + run : count;
        for (size_t i = start + 1; i < end; i++) {
            Value item = items[i];
            size_t to = i;
            while (to > start && sort_before(sort, item, items[to - 1])) to--;
            memmove(&items[to + 1], &items[to], sizeof(Value) * (i - to));
            items[to] = item;
        }
    }
    Value *from = items;
    Value *into = scratch;
    for (size_t width = run; width < count && !sort->failed; width *= 2) {
        for (size_t start = 0; start < count; start += 2 * width) {
            size_t middle = start + width < count ? start + width : count;
            size_t end = start + 2 * width < count ? start + 2 * width : count;
            size_t left = start;
            size_t right = middle;
            size_t out = start;
            /* Two halves that are in order already are only copied. */
            if (middle < end && sort_before(sort, from[middle], from[middle - 1])) {
                while (left < middle && right < end) {
                    into[out++] = sort_before(sort, from[right], from[left]) ? from[right++]
                                                                             : from[left++];
                }
            }
            memcpy(&into[out], &from[left], sizeof(Value) * (middle - left));
            out += middle - left;
            memcpy(&into[out], &from[right], sizeof(Value) * (end - right));
        }
        Value *swap = from;
        from = into;
        into = swap;
    }
    if (from != items) memcpy(items, from, sizeof(Value) * count);
}

static Value native_array_sort(VM *vm, int arg_count, Value *args) {
    ObjArray *array;
    if (!require_args(vm, "array.sort", arg_count, 1, 2) ||
        !require_array(vm, "array.sort", args[0], &array)) return NULL_VAL;
    Sort sort = {vm, SORT_BY_CALL, NULL_VAL, false};
    int count = array->count;
    if (arg_count == 2) {
        if (!IS_CLOSURE(args[1]) && !IS_NATIVE(args[1])) {
            argument_type_error(vm, "array.sort", "a function that compares two items", args[1]);
            return NULL_VAL;
        }
        sort.before = args[1];
    } else {
        sort.by = count > 0 && IS_STRING(array->items[0]) ? SORT_STRINGS : SORT_NUMBERS;
        for (int i = 0; i < count; i++) {
            Value item = array->items[i];
            if (sort.by == SORT_STRINGS ? IS_STRING(item) : IS_NUMERIC(item)) continue;
            char what[128];
            describe_value(vm, item, what, sizeof(what));
            vm_runtime_error_hint(vm, "To sort other items, pass a function: array.sort(items, "
                                      "fn(a, b) return a.age < b.age end).",
                                  "array.sort() needs all numbers or all strings, but item %d "
                                  "is %s.", i, what);
            return NULL_VAL;
        }
    }
    if (count < 2) return args[0];

    size_t size = sizeof(Value) * (size_t)count;
    if (memory_limit_refuses(vm, 2 * size)) return NULL_VAL;
    Value *items = (Value *)malloc(2 * size);
    if (!items) {
        vm_runtime_error(vm, "array.sort() ran out of memory.");
        return NULL_VAL;
    }
    Value *scratch = items + count;
    memcpy(items, array->items, size);
    memcpy(scratch, array->items, size);
    NativeArgRoot items_root = {items, count, vm->native_arg_roots};
    NativeArgRoot scratch_root = {scratch, count, &items_root};
    vm->native_arg_roots = &scratch_root;
    Value sorted = OBJ_VAL(array);
    sort_values(&sort, items, scratch, (size_t)count);
    if (!sort.failed && array->count != count) {
        vm_runtime_error(vm, "The function given to array.sort() changed the length of the "
                             "array.");
        sort.failed = true;
    }
    if (!sort.failed) {
        for (int i = 0; i < count; i++) {
            array->items[i] = items[i];
            gc_write_barrier(vm, (Obj *)array, items[i]);
        }
    }
    vm->native_arg_roots = items_root.previous;
    free(items);
    return sort.failed ? NULL_VAL : sorted;
}

static Value native_array_slice(VM *vm, int arg_count, Value *args) {
    ObjArray *array;
    if (!require_args(vm, "array.slice", arg_count, 2, 3) ||
        !require_array(vm, "array.slice", args[0], &array)) return NULL_VAL;
    int start;
    int end = array->count;
    if (!require_index(vm, "array.slice", "start", args[1], &start) ||
        (arg_count == 3 && !require_index(vm, "array.slice", "end", args[2], &end))) {
        return NULL_VAL;
    }
    if (start < 0) start = array->count + start;
    if (end < 0) end = array->count + end;
    if (start < 0) start = 0;
    if (end > array->count) end = array->count;
    if (end < start) end = start;

    ObjArray *out = new_array(vm);
    vm_push(vm, OBJ_VAL(out));
    for (int i = start; i < end; i++) {
        array_push(vm, out, array->items[i]);
    }
    return vm_pop(vm);
}

static Value native_dict_new(VM *vm, int arg_count, Value *args) {
    (void)args;
    if (!require_args(vm, "dict.new", arg_count, 0, 0)) return NULL_VAL;
    return OBJ_VAL(new_dict(vm));
}

static Value native_dict_has(VM *vm, int arg_count, Value *args) {
    ObjDict *dict;
    if (!require_args(vm, "dict.has", arg_count, 2, 2) ||
        !require_dict(vm, "dict.has", args[0], &dict)) return NULL_VAL;
    Value unused;
    return BOOL_VAL(dict_get_value(dict, args[1], &unused));
}

static Value native_dict_get(VM *vm, int arg_count, Value *args) {
    ObjDict *dict;
    if (!require_args(vm, "dict.get", arg_count, 2, 3) ||
        !require_dict(vm, "dict.get", args[0], &dict)) return NULL_VAL;
    Value value;
    if (dict_get_value(dict, args[1], &value)) return value;
    return arg_count == 3 ? args[2] : NULL_VAL;
}

static Value native_dict_set(VM *vm, int arg_count, Value *args) {
    ObjDict *dict;
    if (!require_args(vm, "dict.set", arg_count, 3, 3) ||
        !require_dict(vm, "dict.set", args[0], &dict) ||
        !require_writable_dict(vm, "dict.set", dict)) return NULL_VAL;
    if (!dict_key_is_valid(args[1])) {
        dict_key_error(vm, "dict.set", args[1]);
        return NULL_VAL;
    }
    dict_set_value(vm, dict, args[1], args[2]);
    return args[2];
}

static Value native_dict_delete(VM *vm, int arg_count, Value *args) {
    ObjDict *dict;
    if (!require_args(vm, "dict.delete", arg_count, 2, 2) ||
        !require_dict(vm, "dict.delete", args[0], &dict) ||
        !require_writable_dict(vm, "dict.delete", dict)) return NULL_VAL;
    return BOOL_VAL(dict_delete_value(dict, args[1]));
}

static Value native_dict_keys(VM *vm, int arg_count, Value *args) {
    ObjDict *dict;
    if (!require_args(vm, "dict.keys", arg_count, 1, 1) ||
        !require_dict(vm, "dict.keys", args[0], &dict)) return NULL_VAL;
    ObjArray *array = new_array(vm);
    vm_push(vm, OBJ_VAL(array));
    for (int i = 0; i < dict->entry_count; i++) {
        DictEntry *entry = &dict->entries[i];
        if (entry->key != DICT_DELETED_KEY) {
            array_push(vm, array, entry->key);
        }
    }
    return vm_pop(vm);
}

static Value native_dict_values(VM *vm, int arg_count, Value *args) {
    ObjDict *dict;
    if (!require_args(vm, "dict.values", arg_count, 1, 1) ||
        !require_dict(vm, "dict.values", args[0], &dict)) return NULL_VAL;
    ObjArray *array = new_array(vm);
    vm_push(vm, OBJ_VAL(array));
    for (int i = 0; i < dict->entry_count; i++) {
        DictEntry *entry = &dict->entries[i];
        if (entry->key != DICT_DELETED_KEY) {
            array_push(vm, array, entry->value);
        }
    }
    return vm_pop(vm);
}

static Value native_dict_require(VM *vm, int arg_count, Value *args) {
    if (arg_count != 2) {
        return arity_error_value(vm, "dict.require", 2, 2, arg_count, "dict.require(d, key)");
    }
    if (!IS_DICT(args[0])) return argument_type_value(vm, "dict.require", "a dict", args[0]);
    Value value;
    if (!IS_STRING(args[1])) {
        if (dict_get_value(AS_DICT(args[0]), args[1], &value)) return value;
        return missing_key_value(vm, args[1]);
    }
    if (dict_get_field(AS_DICT(args[0]), AS_STRING(args[1]), &value)) return value;
    return missing_key_value(vm, args[1]);
}

static Value native_dict_len(VM *vm, int arg_count, Value *args) {
    ObjDict *dict;
    if (!require_args(vm, "dict.len", arg_count, 1, 1) ||
        !require_dict(vm, "dict.len", args[0], &dict)) return NULL_VAL;
    return INT_VAL(dict->count);
}

static Value native_dict_clear(VM *vm, int arg_count, Value *args) {
    ObjDict *dict;
    if (!require_args(vm, "dict.clear", arg_count, 1, 1) ||
        !require_dict(vm, "dict.clear", args[0], &dict) ||
        !require_writable_dict(vm, "dict.clear", dict)) return NULL_VAL;
    dict_clear(dict);
    return NULL_VAL;
}

static Value native_dict_clone(VM *vm, int arg_count, Value *args) {
    ObjDict *dict;
    if (!require_args(vm, "dict.clone", arg_count, 1, 1) ||
        !require_dict(vm, "dict.clone", args[0], &dict)) return NULL_VAL;
    ObjDict *out = new_dict_with_room(vm, dict->count);
    vm_push(vm, OBJ_VAL(out));
    for (int i = 0; i < dict->entry_count; i++) {
        DictEntry *entry = &dict->entries[i];
        if (entry->key != DICT_DELETED_KEY) {
            dict_set_value(vm, out, entry->key, entry->value);
        }
    }
    return vm_pop(vm);
}

static Value native_dict_merge(VM *vm, int arg_count, Value *args) {
    ObjDict *target;
    ObjDict *source;
    if (!require_args(vm, "dict.merge", arg_count, 2, 2) ||
        !require_dict(vm, "dict.merge", args[0], &target) ||
        !require_dict(vm, "dict.merge", args[1], &source) ||
        !require_writable_dict(vm, "dict.merge", target)) return NULL_VAL;
    for (int i = 0; i < source->entry_count; i++) {
        DictEntry *entry = &source->entries[i];
        if (entry->key != DICT_DELETED_KEY) {
            dict_set_value(vm, target, entry->key, entry->value);
        }
    }
    return args[0];
}

static Value native_os_clock(VM *vm, int arg_count, Value *args) {
    (void)args;
    if (!require_args(vm, "os.clock", arg_count, 0, 0)) return NULL_VAL;
    return NUMBER_VAL((double)clock() / (double)CLOCKS_PER_SEC);
}

static Value native_os_time(VM *vm, int arg_count, Value *args) {
    (void)args;
    if (!require_args(vm, "os.time", arg_count, 0, 0)) return NULL_VAL;
    return NUMBER_AUTO_VAL((double)time(NULL));
}

static Value native_os_getenv(VM *vm, int arg_count, Value *args) {
    Value denied;
    if (sandbox_denies(vm, "Reading environment variables", &denied)) return denied;
    ObjString *name;
    if (!require_args(vm, "os.getenv", arg_count, 1, 1) ||
        !require_string(vm, "os.getenv", args[0], &name)) return NULL_VAL;
#ifdef _WIN32
    wchar_t *wide_name = mg_to_wide(string_chars(vm, name));
    const wchar_t *wide = wide_name ? _wgetenv(wide_name) : NULL;
    char *value = wide ? mg_from_wide(wide) : NULL;
    free(wide_name);
    if (!value) return NULL_VAL;
    return OBJ_VAL(take_string(vm, value, (int)strlen(value)));
#else
    const char *value = getenv(string_chars(vm, name));
    if (!value) return NULL_VAL;
    return OBJ_VAL(copy_string(vm, value, (int)strlen(value)));
#endif
}

static Value native_process_platform(VM *vm, int arg_count, Value *args) {
    (void)args;
    if (arg_count != 0) {
        return arity_error_value(vm, "process.platform", 0, 0, arg_count, "process.platform()");
    }
#ifdef _WIN32
    return OBJ_VAL(copy_string(vm, "windows", 7));
#elif defined(__APPLE__)
    return OBJ_VAL(copy_string(vm, "macos", 5));
#elif defined(__linux__)
    return OBJ_VAL(copy_string(vm, "linux", 5));
#else
    return OBJ_VAL(copy_string(vm, "unknown", 7));
#endif
}

static bool path_ends_with(const char *path, const char *suffix) {
    size_t path_len = strlen(path);
    size_t suffix_len = strlen(suffix);
    return suffix_len <= path_len &&
           memcmp(path + path_len - suffix_len, suffix, suffix_len) == 0;
}

/* Reads a whole file. On failure returns false and sets *error to a new
   heap string naming the file (NULL if even that could not be allocated). */
static bool read_file_buffer(const char *path, char **out, size_t *out_len,
                             char **error) {
    FILE *file = mg_fopen(path, "rb");
    if (!file) {
        *error = mg_format("Cannot open '%s'.", path);
        return false;
    }
    if (fseek(file, 0L, SEEK_END) != 0) {
        *error = mg_format("Cannot read '%s'.", path);
        fclose(file);
        return false;
    }
    long size = ftell(file);
    if (size < 0) {
        *error = mg_format("Cannot read the size of '%s'.", path);
        fclose(file);
        return false;
    }
    if ((unsigned long)size > (unsigned long)INT32_MAX) {
        *error = mg_format("'%s' is too large to load.", path);
        fclose(file);
        return false;
    }
    rewind(file);

    char *buffer = (char *)malloc((size_t)size + 1);
    if (!buffer) {
        *error = mg_format("Out of memory reading '%s'.", path);
        fclose(file);
        return false;
    }
    size_t read = fread(buffer, 1, (size_t)size, file);
    if (read != (size_t)size) {
        *error = mg_format("Cannot read '%s'.", path);
        free(buffer);
        fclose(file);
        return false;
    }
    buffer[read] = '\0';
    fclose(file);
    *out = buffer;
    if (out_len) *out_len = read;
    return true;
}

/* Writes or appends `data`; reports failures like read_file_buffer. */
static bool write_file_buffer(const char *path, const char *data, size_t len,
                              bool append, char **error) {
    FILE *file = mg_fopen(path, append ? "ab" : "wb");
    if (!file) {
        *error = mg_format("Cannot open '%s' for writing.", path);
        return false;
    }
    if (len > 0 && fwrite(data, 1, len, file) != len) {
        *error = mg_format("Cannot write '%s'.", path);
        fclose(file);
        return false;
    }
    if (fclose(file) != 0) {
        *error = mg_format("Cannot finish writing '%s'.", path);
        return false;
    }
    return true;
}

static Value native_fs_read(VM *vm, int arg_count, Value *args) {
    Value denied;
    if (sandbox_denies(vm, "File access", &denied)) return denied;
    if (arg_count != 1) return arity_error_value(vm, "fs.read", 1, 1, arg_count, "fs.read(path)");
    if (!IS_STRING(args[0])) return argument_type_value(vm, "fs.read", "a path string", args[0]);
    ObjString *path = AS_STRING(args[0]);
    char *error = NULL;
    char *buffer = NULL;
    size_t buffer_len = 0;
    if (!read_file_buffer(string_chars(vm, path), &buffer, &buffer_len, &error)) {
        Value failure = make_error_value(vm, "IOError", error ? error : "Cannot read the file.",
                                         "Check that the file exists and can be read.");
        free(error);
        return failure;
    }
    return OBJ_VAL(take_text(vm, buffer, (int)buffer_len));
}

static Value native_fs_write_common(VM *vm, int arg_count, Value *args, bool append,
                                    const char *name) {
    Value denied;
    if (sandbox_denies(vm, "File access", &denied)) return denied;
    if (arg_count != 2) {
        return arity_error_value(vm, name, 2, 2, arg_count,
                                 append ? "fs.append(path, text)" : "fs.write(path, text)");
    }
    if (!IS_STRING(args[0])) return argument_type_value(vm, name, "a path string", args[0]);
    if (!IS_STRING(args[1])) return argument_type_value(vm, name, "a string to write", args[1]);
    ObjString *path = AS_STRING(args[0]);
    ObjString *text = AS_STRING(args[1]);
    char *error = NULL;
    if (!write_file_buffer(string_chars(vm, path), string_chars(vm, text),
                           (size_t)text->length, append, &error)) {
        Value failure = make_error_value(vm, "IOError", error ? error : "Cannot write the file.",
                                         "Check that its folder exists and can be written to.");
        free(error);
        return failure;
    }
    return TRUE_VAL;
}

static Value native_fs_write(VM *vm, int arg_count, Value *args) {
    return native_fs_write_common(vm, arg_count, args, false, "fs.write");
}

static Value native_fs_append(VM *vm, int arg_count, Value *args) {
    return native_fs_write_common(vm, arg_count, args, true, "fs.append");
}

static Value native_fs_exists(VM *vm, int arg_count, Value *args) {
    Value denied;
    if (sandbox_denies(vm, "File access", &denied)) return denied;
    if (arg_count != 1) {
        return arity_error_value(vm, "fs.exists", 1, 1, arg_count, "fs.exists(path)");
    }
    if (!IS_STRING(args[0])) return argument_type_value(vm, "fs.exists", "a path string", args[0]);
    return BOOL_VAL(mg_file_exists(string_chars(vm, AS_STRING(args[0])), false));
}

static Value native_fs_remove(VM *vm, int arg_count, Value *args) {
    Value denied;
    if (sandbox_denies(vm, "File access", &denied)) return denied;
    if (arg_count != 1) {
        return arity_error_value(vm, "fs.remove", 1, 1, arg_count, "fs.remove(path)");
    }
    if (!IS_STRING(args[0])) return argument_type_value(vm, "fs.remove", "a path string", args[0]);
    const char *path = string_chars(vm, AS_STRING(args[0]));
    if (mg_remove(path) != 0) {
        return make_errorf_value(vm, "IOError", "Check that the file exists and is not read-only.",
                                 "Cannot remove '%s'.", path);
    }
    return TRUE_VAL;
}

static Value native_fs_rename(VM *vm, int arg_count, Value *args) {
    Value denied;
    if (sandbox_denies(vm, "File access", &denied)) return denied;
    if (arg_count != 2) {
        return arity_error_value(vm, "fs.rename", 2, 2, arg_count, "fs.rename(from, to)");
    }
    if (!IS_STRING(args[0])) return argument_type_value(vm, "fs.rename", "a path string", args[0]);
    if (!IS_STRING(args[1])) return argument_type_value(vm, "fs.rename", "a path string", args[1]);
    const char *from = string_chars(vm, AS_STRING(args[0]));
    const char *to = string_chars(vm, AS_STRING(args[1]));
    if (mg_rename(from, to) != 0) {
        return make_errorf_value(vm, "IOError",
                                 "Check that it exists and that the new path can be written.",
                                 "Cannot rename '%s'.", from);
    }
    return TRUE_VAL;
}

static Value native_fs_cwd(VM *vm, int arg_count, Value *args) {
    Value denied;
    if (sandbox_denies(vm, "The working directory", &denied)) return denied;
    (void)args;
    if (arg_count != 0) return arity_error_value(vm, "fs.cwd", 0, 0, arg_count, "fs.cwd()");
    char buffer[4096];
    if (!mg_getcwd(buffer, sizeof(buffer))) {
        return make_error_value(vm, "IOError", "Cannot read the working directory.", NULL);
    }
    return OBJ_VAL(copy_string(vm, buffer, (int)strlen(buffer)));
}

static bool is_path_separator(char ch) {
    return ch == '/' || ch == '\\';
}

static uint64_t monotonic_ms(void) {
#ifdef _WIN32
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

static void sleep_ms(unsigned int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000u;
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

static Value native_path_join(VM *vm, int arg_count, Value *args) {
    if (arg_count < 1) {
        return arity_error_value(vm, "path.join", 1, -1, arg_count,
                                 "path.join(base, child, ...)");
    }
    size_t total = 0;
    for (int i = 0; i < arg_count; i++) {
        if (!IS_STRING(args[i])) {
            return argument_type_value(vm, "path.join", "strings", args[i]);
        }
        size_t part_size = (size_t)AS_STRING(args[i])->length + 1;
        if (part_size > (size_t)INT_MAX - total) {
            return make_error_value(vm, "RangeError", "path.join() would make a path over 2 GB.",
                                    NULL);
        }
        total += part_size;
    }
    char *buffer = (char *)malloc(total + 1);
    if (!buffer) {
        mg_fatal("Out of memory joining path.");
    }
    int len = 0;
    for (int i = 0; i < arg_count; i++) {
        ObjString *part = AS_STRING(args[i]);
        const char *chars = string_chars(vm, part);
        int start = 0;
        while (start < part->length && is_path_separator(chars[start])) start++;
        if (i == 0) start = 0;
        int part_len = part->length - start;
        if (part_len <= 0) continue;
        if (len > 0 && !is_path_separator(buffer[len - 1])) buffer[len++] = '/';
        memcpy(buffer + len, chars + start, (size_t)part_len);
        len += part_len;
    }
    if (len == 0) buffer[len++] = '.';
    buffer[len] = '\0';
    return OBJ_VAL(take_string(vm, buffer, len));
}

static Value native_path_basename(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) {
        return arity_error_value(vm, "path.basename", 1, 1, arg_count, "path.basename(path)");
    }
    if (!IS_STRING(args[0])) {
        return argument_type_value(vm, "path.basename", "a path string", args[0]);
    }
    ObjString *path = AS_STRING(args[0]);
    const char *chars = string_chars(vm, path);
    int start = path->length;
    while (start > 0 && !is_path_separator(chars[start - 1])) start--;
    return OBJ_VAL(copy_string(vm, chars + start, path->length - start));
}

static Value native_path_dirname(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) {
        return arity_error_value(vm, "path.dirname", 1, 1, arg_count, "path.dirname(path)");
    }
    if (!IS_STRING(args[0])) {
        return argument_type_value(vm, "path.dirname", "a path string", args[0]);
    }
    ObjString *path = AS_STRING(args[0]);
    const char *chars = string_chars(vm, path);
    int end = path->length;
    while (end > 0 && !is_path_separator(chars[end - 1])) end--;
    while (end > 1 && is_path_separator(chars[end - 1])) end--;
    if (end <= 0) return OBJ_VAL(copy_string(vm, ".", 1));
    return OBJ_VAL(copy_string(vm, chars, end));
}

static Value native_path_ext(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) return arity_error_value(vm, "path.ext", 1, 1, arg_count, "path.ext(path)");
    if (!IS_STRING(args[0])) return argument_type_value(vm, "path.ext", "a path string", args[0]);
    ObjString *path = AS_STRING(args[0]);
    const char *chars = string_chars(vm, path);
    int base = path->length;
    while (base > 0 && !is_path_separator(chars[base - 1])) base--;
    for (int i = path->length - 1; i >= base; i--) {
        if (chars[i] == '.') {
            return OBJ_VAL(copy_string(vm, chars + i, path->length - i));
        }
    }
    return OBJ_VAL(copy_string(vm, "", 0));
}

static bool vm_task_detach_child(ObjVMTask *task, VM *child) {
#ifdef _WIN32
    EnterCriticalSection((CRITICAL_SECTION *)task->lock);
    bool cancelled = MG_ATOMIC_LOAD_BOOL(task->cancel_requested) ||
                     MG_ATOMIC_LOAD_BOOL(child->cancel_requested);
    task->child_vm = NULL;
    LeaveCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_lock(&task->lock);
    bool cancelled = MG_ATOMIC_LOAD_BOOL(task->cancel_requested) ||
                     MG_ATOMIC_LOAD_BOOL(child->cancel_requested);
    task->child_vm = NULL;
    pthread_mutex_unlock(&task->lock);
#endif
    return cancelled;
}

/* The error vm.join reports for a child that passed its memory limit. */
static void describe_child_memory_error(ObjVMTask *task, char **kind,
                                        char **message, char **hint) {
    *kind = mg_format("MemoryError");
    *message = mg_format("The VM task's script went over its memory limit of %llu bytes: %s",
                         (unsigned long long)task->memory_limit, task->path);
    *hint = mg_format("Make the script use less memory, or ask the host for a larger limit.");
}

/* Runs the task's script in a fresh VM on this thread. A failure is
   described by new heap strings in *kind, *message and *hint (NULL where
   there is nothing to say, or when memory ran out). */
static void run_isolated_path(ObjVMTask *task, int *result,
                              char **kind, char **message, char **hint) {
    const char *path = task->path;
    *kind = NULL;
    *message = NULL;
    *hint = NULL;

    VM child;
    vm_init(&child);
    child.suppress_error_output = true;
    vm_set_memory_limit(&child, task->memory_limit);
    MG_ATOMIC_STORE_BOOL(child.cancel_requested,
                         MG_ATOMIC_LOAD_BOOL(task->cancel_requested));
    for (int i = 0; i < task->module_path_count; i++) {
        if (!vm_add_module_path(&child, task->module_paths[i])) {
            vm_free(&child);
            *result = INTERPRET_RUNTIME_ERROR;
            *kind = mg_format("MemoryError");
            *message = mg_format("Out of memory starting the VM task for %s.", path);
            return;
        }
    }
    /* The timeout counts from here, so it covers compiling the child too. */
    if (task->timeout_ms >= 0) vm_set_deadline(&child, (uint32_t)task->timeout_ms);

#ifdef _WIN32
    EnterCriticalSection((CRITICAL_SECTION *)task->lock);
    task->child_vm = &child;
    if (MG_ATOMIC_LOAD_BOOL(task->cancel_requested)) {
        MG_ATOMIC_STORE_BOOL(child.cancel_requested, true);
    }
    LeaveCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_lock(&task->lock);
    task->child_vm = &child;
    if (MG_ATOMIC_LOAD_BOOL(task->cancel_requested)) {
        MG_ATOMIC_STORE_BOOL(child.cancel_requested, true);
    }
    pthread_mutex_unlock(&task->lock);
#endif

    InterpretResult run_result;

    if (path_ends_with(path, ".mgc")) {
        ObjFunction *function = vm_load_bytecode(&child, path);
        if (!function) {
            *message = mg_format("Cannot load the bytecode %s: %s", path, vm_last_error(&child));
            vm_task_detach_child(task, &child);
            vm_free(&child);
            *result = INTERPRET_RUNTIME_ERROR;
            *kind = mg_format("BytecodeError");
            *hint = mg_format("Check that the .mgc file exists and matches this Magnesium version.");
            return;
        }
        run_result = vm_run_function(&child, function);
    } else {
        char *read_error = NULL;
        char *source = NULL;
        size_t source_len = 0;
        if (!read_file_buffer(path, &source, &source_len, &read_error)) {
            vm_task_detach_child(task, &child);
            vm_free(&child);
            *result = INTERPRET_RUNTIME_ERROR;
            *kind = mg_format("IOError");
            *message = read_error;
            *hint = mg_format("Check that the script exists and can be read.");
            return;
        }
        if (memchr(source, '\0', source_len) != NULL) {
            free(source);
            vm_task_detach_child(task, &child);
            vm_free(&child);
            *result = INTERPRET_RUNTIME_ERROR;
            *kind = mg_format("CompileError");
            *message = mg_format("%s contains a NUL byte.", path);
            *hint = mg_format("Remove it. A script cannot contain NUL bytes.");
            return;
        }
        ObjFunction *function = vm_compile_named(&child, source, path);
        if (!function && strcmp(child.last_error_kind, "MemoryError") == 0) {
            free(source);
            vm_task_detach_child(task, &child);
            vm_free(&child);
            *result = INTERPRET_RUNTIME_ERROR;
            describe_child_memory_error(task, kind, message, hint);
            return;
        }
        if (!function) {
            free(source);
            vm_task_detach_child(task, &child);
            vm_free(&child);
            *result = INTERPRET_COMPILE_ERROR;
            *kind = mg_format("CompileError");
            *message = mg_format("The VM task's script does not compile: %s", path);
            *hint = mg_format("Run the script on its own to see its errors.");
            return;
        }
        run_result = vm_run_function(&child, function);
        free(source);
    }

    bool cancelled = vm_task_detach_child(task, &child);
    char *child_error = mg_format("%s", child.last_error_message);
    bool deadline_expired = run_result == INTERPRET_RUNTIME_ERROR &&
                            strcmp(child.last_error_kind, "DeadlineError") == 0;
    bool memory_exceeded = run_result == INTERPRET_RUNTIME_ERROR &&
                           strcmp(child.last_error_kind, "MemoryError") == 0;

    vm_free(&child);
    *result = run_result;
    if (cancelled) {
        *result = INTERPRET_RUNTIME_ERROR;
        *kind = mg_format("CancelledError");
        *message = mg_format("The VM task was cancelled: %s", path);
    } else if (deadline_expired) {
        *kind = mg_format("DeadlineError");
        *message = mg_format("The VM task ran past its %d ms deadline: %s",
                             task->timeout_ms, path);
        *hint = mg_format("Give vm.spawn() a larger timeout, or make the script finish sooner.");
    } else if (memory_exceeded) {
        describe_child_memory_error(task, kind, message, hint);
    } else if (run_result == INTERPRET_COMPILE_ERROR) {
        *kind = mg_format("CompileError");
        *message = mg_format("The VM task's script does not compile: %s", path);
        *hint = mg_format("Run the script on its own to see its errors.");
    } else if (run_result == INTERPRET_RUNTIME_ERROR) {
        *kind = mg_format("RuntimeError");
        if (child_error && child_error[0] != '\0') {
            *message = child_error;
            child_error = NULL;
        } else {
            *message = mg_format("The VM task's script failed: %s", path);
        }
        *hint = mg_format("Run the script on its own to see where it fails.");
    }
    free(child_error);
}

/* Records the task's outcome, taking over the heap strings describing a
   failure. */
static void vm_task_finish(ObjVMTask *task, int result,
                           char *kind, char *message, char *hint) {
#ifdef _WIN32
    EnterCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_lock(&task->lock);
#endif
    task->result = result;
    free(task->error_kind);
    free(task->error_message);
    free(task->error_hint);
    task->error_kind = kind;
    task->error_message = message;
    task->error_hint = hint;
    task->state = VM_TASK_DONE;
#ifdef _WIN32
    LeaveCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_unlock(&task->lock);
#endif
}

static bool vm_task_is_done(ObjVMTask *task) {
#ifdef _WIN32
    EnterCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_lock(&task->lock);
#endif
    bool done = task->state == VM_TASK_DONE;
#ifdef _WIN32
    LeaveCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_unlock(&task->lock);
#endif
    return done;
}

static bool vm_task_track(VM *vm, ObjVMTask *task) {
    if (vm->vm_tasks.count >= vm->vm_tasks.capacity) {
        int old_capacity = vm->vm_tasks.capacity;
        int new_capacity = old_capacity < 8 ? 8 : old_capacity * 2;
        ObjVMTask **items = (ObjVMTask **)realloc(
            vm->vm_tasks.items, sizeof(ObjVMTask *) * (size_t)new_capacity);
        if (!items) return false;
        vm->vm_tasks.items = items;
        vm->vm_tasks.capacity = new_capacity;
    }
    vm->vm_tasks.items[vm->vm_tasks.count++] = task;
    return true;
}

/* The child VM searches the same module directories as its parent. */
static bool vm_task_copy_module_paths(ObjVMTask *task, VM *vm) {
    if (vm->module_path_count == 0) return true;
    task->module_paths = (char **)calloc((size_t)vm->module_path_count, sizeof(char *));
    if (!task->module_paths) return false;
    for (int i = 0; i < vm->module_path_count; i++) {
        size_t length = strlen(vm->module_paths[i]);
        char *copy = (char *)malloc(length + 1);
        if (!copy) return false;
        memcpy(copy, vm->module_paths[i], length + 1);
        task->module_paths[i] = copy;
        task->module_path_count = i + 1;
    }
    return true;
}

static void vm_task_untrack(VM *vm, ObjVMTask *task) {
    for (int i = 0; i < vm->vm_tasks.count; i++) {
        if (vm->vm_tasks.items[i] == task) {
            vm->vm_tasks.count--;
            if (i < vm->vm_tasks.count) {
                memmove(vm->vm_tasks.items + i, vm->vm_tasks.items + i + 1,
                        sizeof(ObjVMTask *) * (size_t)(vm->vm_tasks.count - i));
            }
            return;
        }
    }
}

#ifndef _WIN32
static void *isolated_vm_task_main(void *arg) {
    ObjVMTask *task = (ObjVMTask *)arg;
    int result = INTERPRET_RUNTIME_ERROR;
    char *kind;
    char *message;
    char *hint;
    run_isolated_path(task, &result, &kind, &message, &hint);
    vm_task_finish(task, result, kind, message, hint);
    return NULL;
}
#else
static DWORD WINAPI isolated_vm_task_main(LPVOID arg) {
    ObjVMTask *task = (ObjVMTask *)arg;
    int result = INTERPRET_RUNTIME_ERROR;
    char *kind;
    char *message;
    char *hint;
    run_isolated_path(task, &result, &kind, &message, &hint);
    vm_task_finish(task, result, kind, message, hint);
    return 0;
}
#endif

static void vm_task_join_if_needed(ObjVMTask *task) {
    bool should_join = false;
#ifdef _WIN32
    EnterCriticalSection((CRITICAL_SECTION *)task->lock);
    if (task->started && !task->joined) {
        task->joined = true;
        should_join = true;
    }
    LeaveCriticalSection((CRITICAL_SECTION *)task->lock);
    if (should_join) {
        WaitForSingleObject((HANDLE)task->thread, INFINITE);
        CloseHandle((HANDLE)task->thread);
        task->thread = NULL;
    }
#else
    pthread_mutex_lock(&task->lock);
    if (task->started && !task->joined) {
        task->joined = true;
        should_join = true;
    }
    pthread_mutex_unlock(&task->lock);
    if (should_join) {
        pthread_join(task->thread, NULL);
    }
#endif
}

static bool vm_task_try_join_if_done(ObjVMTask *task) {
    if (!vm_task_is_done(task)) return false;
    vm_task_join_if_needed(task);
    return true;
}

static void vm_task_request_cancel(ObjVMTask *task);
static MG_NOINLINE bool vm_interrupted(VM *vm);

/* Waits about ms milliseconds for the child's thread, returning as soon as
   it ends. */
static void vm_task_wait_briefly(ObjVMTask *task, unsigned int ms) {
#ifdef _WIN32
    /* Sleep(1) rounds up to the ~15 ms system tick, so wait on the thread
       itself: that returns the moment it ends. */
    HANDLE thread = NULL;
    EnterCriticalSection((CRITICAL_SECTION *)task->lock);
    if (task->started && !task->joined) thread = (HANDLE)task->thread;
    LeaveCriticalSection((CRITICAL_SECTION *)task->lock);
    if (thread) {
        WaitForSingleObject(thread, (DWORD)ms);
        return;
    }
#else
    (void)task;
#endif
    sleep_ms(ms);
}

/* Waits for a vm.spawn child, up to timeout_ms, or without a limit when it
   is negative. The waiting VM's own deadline and cancellation still apply,
   as in the dispatch loop: when either fires, the child is cancelled and
   waited for (it stops within INTERRUPT_CHECK_INTERVAL calls or loop
   iterations), the error is reported on the waiting VM, and *interrupted
   is set. Returns false on a timeout or an interruption. */
static bool vm_task_join_with_timeout(VM *vm, ObjVMTask *task, int timeout_ms,
                                      bool *interrupted) {
    *interrupted = false;
    uint64_t limit = timeout_ms < 0 ? 0 : monotonic_ms() + (uint64_t)timeout_ms;
    while (!vm_task_is_done(task)) {
        if (MG_ATOMIC_LOAD_BOOL(vm->cancel_requested) ||
            (vm->deadline_ms != 0 && monotonic_ms() >= vm->deadline_ms)) {
            vm_task_request_cancel(task);
            vm_task_join_if_needed(task);
            vm_interrupted(vm);
            *interrupted = true;
            return false;
        }
        if (timeout_ms >= 0 && monotonic_ms() >= limit) return false;
        vm_task_wait_briefly(task, 1);
    }
    vm_task_join_if_needed(task);
    return true;
}

static void vm_task_request_cancel(ObjVMTask *task) {
#ifdef _WIN32
    EnterCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_lock(&task->lock);
#endif
    MG_ATOMIC_STORE_BOOL(task->cancel_requested, true);
    if (task->child_vm) {
        MG_ATOMIC_STORE_BOOL(task->child_vm->cancel_requested, true);
    }
#ifdef _WIN32
    LeaveCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_unlock(&task->lock);
#endif
}

void vm_task_destroy(ObjVMTask *task) {
    if (!task) return;
    vm_task_join_if_needed(task);
#ifdef _WIN32
    if (task->lock) {
        DeleteCriticalSection((CRITICAL_SECTION *)task->lock);
        free(task->lock);
    }
#else
    pthread_mutex_destroy(&task->lock);
#endif
    free(task->path);
    for (int i = 0; i < task->module_path_count; i++) {
        free(task->module_paths[i]);
    }
    free(task->module_paths);
    free(task->error_kind);
    free(task->error_message);
    free(task->error_hint);
}

static Value native_vm_spawn(VM *vm, int arg_count, Value *args) {
    Value denied;
    if (sandbox_denies(vm, "Starting an isolated VM", &denied)) return denied;
    if (arg_count != 1 && arg_count != 2) {
        return arity_error_value(vm, "vm.spawn", 1, 2, arg_count,
                                 "vm.spawn(path) or vm.spawn(path, timeout_ms)");
    }
    if (!IS_STRING(args[0])) {
        return argument_type_value(vm, "vm.spawn", "the path of a .mg or .mgc file", args[0]);
    }
    int timeout_ms = -1;
    if (arg_count == 2 && !IS_NULL(args[1]) &&
        (!numeric_to_int(args[1], &timeout_ms) || timeout_ms < 0)) {
        char what[128];
        describe_value(vm, args[1], what, sizeof(what));
        return make_errorf_value(vm, "RangeError", "Pass null for no timeout.",
                                 "vm.spawn() needs a timeout of 0 or more milliseconds, but got "
                                 "%s.", what);
    }

    ObjString *path_string = AS_STRING(args[0]);
    const char *path = string_chars(vm, path_string);
    /* Resolve against the calling script like an import. An unresolved path
       is passed on unchanged so the child reports the IOError. */
    char resolved[4096];
    ObjString *caller = vm->frame_count > 0
        ? vm->frames[vm->frame_count - 1].closure->function->source_name : NULL;
    if (vm_resolve_module_path(vm, caller ? string_chars(vm, caller) : NULL, path, false,
                               resolved, sizeof(resolved))) {
        path = resolved;
    }
    ObjVMTask *task = new_vm_task(vm, path);
    task->timeout_ms = timeout_ms;
    task->memory_limit = vm->memory_limit;
    vm_push(vm, OBJ_VAL(task));

    if (!vm_task_copy_module_paths(task, vm) || !vm_task_track(vm, task)) {
        vm_pop(vm);
        return make_error_value(vm, "MemoryError", "Out of memory starting the VM task.", NULL);
    }
#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, 0, isolated_vm_task_main, task, 0, NULL);
    if (!thread) {
        vm_task_untrack(vm, task);
        vm_pop(vm);
        return make_error_value(vm, "ThreadError", "Cannot start a thread for the VM task.",
                                "The system may be at its thread limit.");
    }
    EnterCriticalSection((CRITICAL_SECTION *)task->lock);
    task->thread = thread;
    task->started = true;
    LeaveCriticalSection((CRITICAL_SECTION *)task->lock);
    vm_pop(vm);
    return OBJ_VAL(task);
#else
    if (pthread_create(&task->thread, NULL, isolated_vm_task_main, task) != 0) {
        vm_task_untrack(vm, task);
        vm_pop(vm);
        return make_error_value(vm, "ThreadError", "Cannot start a thread for the VM task.",
                                "The system may be at its thread limit.");
    }
    pthread_mutex_lock(&task->lock);
    task->started = true;
    pthread_mutex_unlock(&task->lock);
    vm_pop(vm);
    return OBJ_VAL(task);
#endif
}

static Value native_vm_status(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) {
        return arity_error_value(vm, "vm.status", 1, 1, arg_count, "vm.status(task)");
    }
    if (!IS_VM_TASK(args[0])) {
        return argument_type_value(vm, "vm.status", "a task from vm.spawn()", args[0]);
    }
    ObjVMTask *task = AS_VM_TASK(args[0]);
#ifdef _WIN32
    EnterCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_lock(&task->lock);
#endif
    VMTaskState state = task->state;
    int result = task->result;
#ifdef _WIN32
    LeaveCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_unlock(&task->lock);
#endif
    const char *status = "running";
    if (state == VM_TASK_DONE) {
        status = result == INTERPRET_OK ? "ok" : "error";
    }
    return OBJ_VAL(copy_string(vm, status, (int)strlen(status)));
}

static Value native_vm_join(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1 && arg_count != 2) {
        return arity_error_value(vm, "vm.join", 1, 2, arg_count,
                                 "vm.join(task) or vm.join(task, timeout_ms)");
    }
    if (!IS_VM_TASK(args[0])) {
        return argument_type_value(vm, "vm.join", "a task from vm.spawn()", args[0]);
    }
    int timeout_ms = -1;
    if (arg_count == 2) {
        if (!numeric_to_int(args[1], &timeout_ms) || timeout_ms < 0) {
            char what[128];
            describe_value(vm, args[1], what, sizeof(what));
            return make_errorf_value(vm, "RangeError", NULL,
                                     "vm.join() needs a timeout of 0 or more milliseconds, but "
                                     "got %s.", what);
        }
        if (timeout_ms < 0) timeout_ms = 0;
    }

    ObjVMTask *task = AS_VM_TASK(args[0]);
    bool interrupted = false;
    if (!vm_task_join_with_timeout(vm, task, timeout_ms, &interrupted)) {
        /* This VM's deadline or cancellation, already reported. */
        if (interrupted) return NULL_VAL;
        return make_errorf_value(vm, "TimeoutError",
                                 "vm.try_join(task) checks without waiting, and vm.cancel(task) "
                                 "stops it.",
                                 "The VM task did not finish within %d ms.", timeout_ms);
    }
    vm_task_untrack(vm, task);

    int result;
#ifdef _WIN32
    EnterCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_lock(&task->lock);
#endif
    result = task->result;
    char *kind = task->error_kind ? mg_format("%s", task->error_kind) : NULL;
    char *message = task->error_message ? mg_format("%s", task->error_message) : NULL;
    char *hint = task->error_hint ? mg_format("%s", task->error_hint) : NULL;
    task->state = VM_TASK_DONE;
#ifdef _WIN32
    LeaveCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_unlock(&task->lock);
#endif

    Value outcome = TRUE_VAL;
    if (result != INTERPRET_OK) {
        outcome = make_error_value(vm,
                                   kind && kind[0] ? kind : "RuntimeError",
                                   message && message[0] ? message : "The VM task's script failed.",
                                   hint && hint[0] ? hint : "Run the script on its own to see its error.");
    }
    free(kind);
    free(message);
    free(hint);
    return outcome;
}

static Value native_vm_cancel(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) {
        return arity_error_value(vm, "vm.cancel", 1, 1, arg_count, "vm.cancel(task)");
    }
    if (!IS_VM_TASK(args[0])) {
        return argument_type_value(vm, "vm.cancel", "a task from vm.spawn()", args[0]);
    }
    vm_task_request_cancel(AS_VM_TASK(args[0]));
    return TRUE_VAL;
}

static Value native_vm_try_join(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) {
        return arity_error_value(vm, "vm.try_join", 1, 1, arg_count, "vm.try_join(task)");
    }
    if (!IS_VM_TASK(args[0])) {
        return argument_type_value(vm, "vm.try_join", "a task from vm.spawn()", args[0]);
    }

    ObjVMTask *task = AS_VM_TASK(args[0]);
    if (!vm_task_try_join_if_done(task)) return FALSE_VAL;
    vm_task_untrack(vm, task);

    int result;
#ifdef _WIN32
    EnterCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_lock(&task->lock);
#endif
    result = task->result;
    char *kind = task->error_kind ? mg_format("%s", task->error_kind) : NULL;
    char *message = task->error_message ? mg_format("%s", task->error_message) : NULL;
    char *hint = task->error_hint ? mg_format("%s", task->error_hint) : NULL;
#ifdef _WIN32
    LeaveCriticalSection((CRITICAL_SECTION *)task->lock);
#else
    pthread_mutex_unlock(&task->lock);
#endif

    Value outcome = TRUE_VAL;
    if (result != INTERPRET_OK) {
        outcome = make_error_value(vm,
                                   kind && kind[0] ? kind : "RuntimeError",
                                   message && message[0] ? message : "The VM task's script failed.",
                                   hint && hint[0] ? hint : "Run the script on its own to see its error.");
    }
    free(kind);
    free(message);
    free(hint);
    return outcome;
}

static void define_native_with_userdata(VM *vm, const char *name, NativeFn function, int arity,
                                        void *userdata, void (*userdata_finalizer)(void *),
                                        bool copy_args) {
    ObjString *str = copy_string(vm, name, (int)strlen(name));
    vm_push(vm, OBJ_VAL(str));
    ObjNative *native = new_native(vm, function, str, arity);
    native->copy_args = copy_args;
    native->userdata = userdata;
    native->userdata_finalizer = userdata_finalizer;
    vm_push(vm, OBJ_VAL(native));
    table_set(&vm->globals, str, OBJ_VAL(native));
    vm_pop(vm);
    vm_pop(vm);
}

static void define_native(VM *vm, const char *name, NativeFn function, int arity) {
    define_native_with_userdata(vm, name, function, arity, NULL, NULL, false);
}

static void define_global_value(VM *vm, const char *name, Value value) {
    vm_push(vm, value);
    ObjString *str = copy_string(vm, name, (int)strlen(name));
    table_set(&vm->globals, str, value);
    vm_pop(vm);
}

/* The standard module being defined, whose name prefixes its functions'
   names, so errors and printed values say math.sqrt rather than sqrt. */
static MG_THREAD_LOCAL const char *std_table_name = NULL;

static void define_native_field(VM *vm, ObjDict *dict, const char *name,
                                NativeFn function, int arity) {
    ObjString *key = copy_string(vm, name, (int)strlen(name));
    vm_push(vm, OBJ_VAL(key));
    ObjString *full_name = key;
    if (std_table_name) {
        char *text = mg_format("%s.%s", std_table_name, name);
        if (text) {
            full_name = copy_string(vm, text, (int)strlen(text));
            free(text);
        }
    }
    vm_push(vm, OBJ_VAL(full_name));
    ObjNative *native = new_native(vm, function, full_name, arity);
    native->copy_args = false;
    native->switches = function == native_coroutine_resume || function == native_coroutine_yield;
    vm_push(vm, OBJ_VAL(native));
    dict_set(vm, dict, key, OBJ_VAL(native));
    vm_pop(vm);
    vm_pop(vm);
    vm_pop(vm);
}

static ObjDict *define_std_table(VM *vm, const char *name) {
    ObjDict *dict = new_dict(vm);
    define_global_value(vm, name, OBJ_VAL(dict));
    std_table_name = name;
    return dict;
}

static void install_stdlib(VM *vm) {
    ObjDict *module_cache = new_dict(vm);
    define_global_value(vm, "@modules", OBJ_VAL(module_cache));

    define_native(vm, "assert", native_assert, -1);
    define_native(vm, "error", native_error, -1);
    define_native(vm, "input", native_input, -1);

    ObjDict *math_table = define_std_table(vm, "math");
    define_native_field(vm, math_table, "abs", native_math_abs, 1);
    define_native_field(vm, math_table, "floor", native_math_floor, 1);
    define_native_field(vm, math_table, "ceil", native_math_ceil, 1);
    define_native_field(vm, math_table, "sqrt", native_math_sqrt, 1);
    define_native_field(vm, math_table, "sin", native_math_sin, 1);
    define_native_field(vm, math_table, "cos", native_math_cos, 1);
    define_native_field(vm, math_table, "tan", native_math_tan, 1);
    define_native_field(vm, math_table, "asin", native_math_asin, 1);
    define_native_field(vm, math_table, "acos", native_math_acos, 1);
    define_native_field(vm, math_table, "atan", native_math_atan, 1);
    define_native_field(vm, math_table, "atan2", native_math_atan2, 2);
    define_native_field(vm, math_table, "pow", native_math_pow, 2);
    define_native_field(vm, math_table, "min", native_math_min, -1);
    define_native_field(vm, math_table, "max", native_math_max, -1);
    define_native_field(vm, math_table, "random", native_math_random, -1);
    define_native_field(vm, math_table, "randomseed", native_math_randomseed, 1);
    define_native_field(vm, math_table, "round", native_math_round, 1);
    define_native_field(vm, math_table, "clamp", native_math_clamp, 3);
    dict_set(vm, math_table, copy_string(vm, "pi", 2), NUMBER_VAL(3.14159265358979323846));
    dict_set(vm, math_table, copy_string(vm, "huge", 4), NUMBER_VAL(INFINITY));

    ObjDict *bit_table = define_std_table(vm, "bit");
    define_native_field(vm, bit_table, "band", native_bit_band, -1);
    define_native_field(vm, bit_table, "bor", native_bit_bor, -1);
    define_native_field(vm, bit_table, "bxor", native_bit_bxor, -1);
    define_native_field(vm, bit_table, "bnot", native_bit_bnot, 1);
    define_native_field(vm, bit_table, "lshift", native_bit_lshift, 2);
    define_native_field(vm, bit_table, "rshift", native_bit_rshift, 2);
    define_native_field(vm, bit_table, "arshift", native_bit_arshift, 2);

    ObjDict *string_table = define_std_table(vm, "string");
    define_native_field(vm, string_table, "len", native_string_len, 1);
    define_native_field(vm, string_table, "lower", native_string_lower, 1);
    define_native_field(vm, string_table, "upper", native_string_upper, 1);
    define_native_field(vm, string_table, "sub", native_string_sub, -1);
    define_native_field(vm, string_table, "find", native_string_find, -1);
    define_native_field(vm, string_table, "trim", native_string_trim, 1);
    define_native_field(vm, string_table, "byte", native_string_byte, -1);
    define_native_field(vm, string_table, "char", native_string_char, -1);
    define_native_field(vm, string_table, "split", native_string_split, 2);
    define_native_field(vm, string_table, "contains", native_string_contains, 2);
    define_native_field(vm, string_table, "starts_with", native_string_starts_with, 2);
    define_native_field(vm, string_table, "ends_with", native_string_ends_with, 2);
    define_native_field(vm, string_table, "repeat", native_string_repeat, 2);
    define_native_field(vm, string_table, "reverse", native_string_reverse, 1);
    define_native_field(vm, string_table, "replace", native_string_replace, 3);
    define_native_field(vm, string_table, "at", native_string_at, 2);

    ObjDict *array_table = define_std_table(vm, "array");
    define_native_field(vm, array_table, "new", native_array_new, 0);
    define_native_field(vm, array_table, "len", native_array_len, 1);
    define_native_field(vm, array_table, "push", native_array_push, 2);
    define_native_field(vm, array_table, "pop", native_array_pop, 1);
    define_native_field(vm, array_table, "insert", native_array_insert, -1);
    define_native_field(vm, array_table, "remove", native_array_remove, -1);
    define_native_field(vm, array_table, "get", native_array_get, 2);
    define_native_field(vm, array_table, "at", native_array_get, 2);
    define_native_field(vm, array_table, "clear", native_array_clear, 1);
    define_native_field(vm, array_table, "contains", native_array_contains, 2);
    define_native_field(vm, array_table, "index_of", native_array_index_of, 2);
    define_native_field(vm, array_table, "first", native_array_first, 1);
    define_native_field(vm, array_table, "last", native_array_last, 1);
    define_native_field(vm, array_table, "extend", native_array_extend, 2);
    define_native_field(vm, array_table, "slice", native_array_slice, -1);
    define_native_field(vm, array_table, "sort", native_array_sort, -1);

    ObjDict *dict_table = define_std_table(vm, "dict");
    define_native_field(vm, dict_table, "new", native_dict_new, 0);
    define_native_field(vm, dict_table, "has", native_dict_has, 2);
    define_native_field(vm, dict_table, "get", native_dict_get, -1);
    define_native_field(vm, dict_table, "set", native_dict_set, 3);
    define_native_field(vm, dict_table, "delete", native_dict_delete, 2);
    define_native_field(vm, dict_table, "keys", native_dict_keys, 1);
    define_native_field(vm, dict_table, "values", native_dict_values, 1);
    define_native_field(vm, dict_table, "require", native_dict_require, 2);
    define_native_field(vm, dict_table, "len", native_dict_len, 1);
    define_native_field(vm, dict_table, "clear", native_dict_clear, 1);
    define_native_field(vm, dict_table, "clone", native_dict_clone, 1);
    define_native_field(vm, dict_table, "merge", native_dict_merge, 2);

    ObjDict *io_table = define_std_table(vm, "io");
    define_native_field(vm, io_table, "write", native_io_write, -1);
    define_native_field(vm, io_table, "read_line", native_input, -1);
    define_native_field(vm, io_table, "read_file", native_fs_read, 1);
    define_native_field(vm, io_table, "write_file", native_fs_write, 2);
    define_native_field(vm, io_table, "append_file", native_fs_append, 2);

    ObjDict *fs_table = define_std_table(vm, "fs");
    define_native_field(vm, fs_table, "read", native_fs_read, 1);
    define_native_field(vm, fs_table, "write", native_fs_write, 2);
    define_native_field(vm, fs_table, "append", native_fs_append, 2);
    define_native_field(vm, fs_table, "exists", native_fs_exists, 1);
    define_native_field(vm, fs_table, "remove", native_fs_remove, 1);
    define_native_field(vm, fs_table, "rename", native_fs_rename, 2);
    define_native_field(vm, fs_table, "cwd", native_fs_cwd, 0);

    ObjDict *path_table = define_std_table(vm, "path");
    define_native_field(vm, path_table, "join", native_path_join, -1);
    define_native_field(vm, path_table, "basename", native_path_basename, 1);
    define_native_field(vm, path_table, "dirname", native_path_dirname, 1);
    define_native_field(vm, path_table, "ext", native_path_ext, 1);

    ObjDict *os_table = define_std_table(vm, "os");
    define_native_field(vm, os_table, "clock", native_os_clock, 0);
    define_native_field(vm, os_table, "time", native_os_time, 0);
    define_native_field(vm, os_table, "getenv", native_os_getenv, 1);

    ObjDict *process_table = define_std_table(vm, "process");
    define_native_field(vm, process_table, "clock", native_os_clock, 0);
    define_native_field(vm, process_table, "time", native_os_time, 0);
    define_native_field(vm, process_table, "getenv", native_os_getenv, 1);
    define_native_field(vm, process_table, "cwd", native_fs_cwd, 0);
    define_native_field(vm, process_table, "platform", native_process_platform, 0);

    ObjDict *task_table = define_std_table(vm, "task");
    define_native_field(vm, task_table, "run", native_task_run, 1);

    ObjDict *coroutine_table = define_std_table(vm, "coroutine");
    define_native_field(vm, coroutine_table, "create", native_coroutine_create, 1);
    define_native_field(vm, coroutine_table, "resume", native_coroutine_resume, 1);
    define_native_field(vm, coroutine_table, "yield", native_coroutine_yield, -1);
    define_native_field(vm, coroutine_table, "status", native_coroutine_status, 1);

    ObjDict *vm_table = define_std_table(vm, "vm");
    define_native_field(vm, vm_table, "spawn", native_vm_spawn, -1);
    define_native_field(vm, vm_table, "status", native_vm_status, 1);
    define_native_field(vm, vm_table, "join", native_vm_join, -1);
    define_native_field(vm, vm_table, "cancel", native_vm_cancel, 1);
    define_native_field(vm, vm_table, "try_join", native_vm_try_join, 1);
    std_table_name = NULL;
}

static Value native___ffi_bind(VM *vm, int arg_count, Value *args) {
    Value denied;
    if (sandbox_denies(vm, "Binding C functions", &denied)) return denied;
    if (arg_count != 2 || !IS_STRING(args[0]) || !IS_NUMERIC(args[1])) return NULL_VAL;
    ObjString *name_string = AS_STRING(args[0]);
    const char *name = string_chars(vm, name_string);
    int arity;
    if (!whole_to_int(args[1], &arity) || (arity != 1 && arity != 2)) {
        vm_runtime_error(vm, "An extern function must take 1 or 2 parameters.");
        return NULL_VAL;
    }
    
#ifdef _WIN32
    HMODULE modules[4];
    modules[0] = GetModuleHandle(NULL);
    modules[1] = GetModuleHandleA("ucrtbase.dll");
    if (!modules[1]) modules[1] = LoadLibraryA("ucrtbase.dll");
    modules[2] = GetModuleHandleA("msvcrt.dll");
    if (!modules[2]) modules[2] = LoadLibraryA("msvcrt.dll");
    modules[3] = GetModuleHandleA("vcruntime140.dll");
    if (!modules[3]) modules[3] = LoadLibraryA("vcruntime140.dll");
    void *ptr = NULL;
    for (int i = 0; i < 4 && !ptr; i++) {
        if (modules[i]) {
            ptr = (void *)GetProcAddress(modules[i], name);
        }
    }
    if (!ptr) {
        vm_runtime_error(vm, "Cannot find the C function '%s'.", name);
        return NULL_VAL;
    }
#else
    void *ptr = dlsym(RTLD_DEFAULT, name);
    if (!ptr) {
        vm_runtime_error(vm, "Cannot find the C function '%s': %s.", name, dlerror());
        return NULL_VAL;
    }
#endif
    return OBJ_VAL(new_ffi(vm, ptr, name_string, arity));
}

static Value native_task_run(VM *vm, int arg_count, Value *args) {
    if (!require_args(vm, "task.run", arg_count, 1, 1)) return NULL_VAL;
    if (!IS_CLOSURE(args[0])) {
        argument_type_error(vm, "task.run", wanted_function(args[0]), args[0]);
        return NULL_VAL;
    }

    if (vm->task_queue.count >= vm->task_queue.capacity) {
        int old_capacity = vm->task_queue.capacity;
        if (old_capacity > INT_MAX / 2) {
            vm_runtime_error(vm, "Too many scheduled tasks.");
            return NULL_VAL;
        }
        int new_capacity = old_capacity < 8 ? 8 : old_capacity * 2;
        ObjClosure **items = realloc(vm->task_queue.items,
            sizeof(ObjClosure *) * (size_t)new_capacity);
        if (!items) {
            vm_runtime_error(vm, "Out of memory scheduling the task.");
            return NULL_VAL;
        }
        vm->task_queue.items = items;
        vm->task_queue.capacity = new_capacity;
    }

    vm->task_queue.items[vm->task_queue.count++] = AS_CLOSURE(args[0]);
    return NULL_VAL;
}

/* Module loading is handled at compile time (see compiler.c). */

/* ========================================================================
 * VM Init / Free
 * ======================================================================== */
void vm_init(VM *vm) {
    memset(vm, 0, sizeof(*vm));
    vm_clear_error(vm);
    vm->frame_count = 0;
    vm->frames = (CallFrame *)mg_xmalloc(sizeof(CallFrame) * FRAMES_INIT_SIZE);
    vm->frame_capacity = FRAMES_INIT_SIZE;
    vm->stack = (Value *)malloc(sizeof(Value) * STACK_INIT_SIZE);
    if (!vm->stack) {
        mg_fatal("Out of memory allocating VM stack.");
    }
    for (int i = 0; i < STACK_INIT_SIZE; i++) {
        vm->stack[i] = NULL_VAL;
    }
    vm->stack_size = 0;
    vm->stack_capacity = STACK_INIT_SIZE;
    vm->stack_top = 0;
    table_init(&vm->globals);
    memset(vm->field_ic, 0, sizeof(vm->field_ic));
    memset(vm->method_ic, 0, sizeof(vm->method_ic));
    table_init(&vm->strings);
    vm->open_upvalues = NULL;
    vm->host_roots = NULL;
    vm->native_arg_roots = NULL;
    vm->current_coroutine = NULL;
    vm->yield_requested = false;
    vm->yield_count = 0;
    vm->native_return_count = 0;
    for (int i = 0; i < 256; i++) {
        vm->yield_values[i] = NULL_VAL;
        vm->native_return_values[i] = NULL_VAL;
    }
    vm->saved_contexts = NULL;
    atomic_init(&vm->cancel_requested, false);
    vm->deadline_ms = 0;
    vm->interrupt_counter = INTERRUPT_CHECK_INTERVAL;
    vm->interrupt_period = INTERRUPT_CHECK_INTERVAL;
    random_seed_state(vm, MG_DEFAULT_RANDOM_SEED);
    vm->upvalue_cache = NULL;
    vm->upvalue_cache_capacity = 0;
    vm->task_queue.items = NULL;
    vm->task_queue.count = 0;
    vm->task_queue.capacity = 0;
    vm->vm_tasks.items = NULL;
    vm->vm_tasks.count = 0;
    vm->vm_tasks.capacity = 0;
    vm->int_str_cache = NULL;
    vm->int_str_cache_used = NULL;
    vm->int_str_cache_used_count = 0;
    vm->young = NULL;
    vm->young_count = 0;
    vm->young_capacity = 0;
    vm->host_from = 0;
    vm->host_to = 0;
    vm->native_from = 0;
    vm->calling_native = NULL;
    vm->large_objects = NULL;
    vm->bytes_allocated = 0;
    vm->young_bytes = 0;
    vm->next_gc = GC_MIN_GROWTH_BYTES;
    vm->nursery_limit = GC_NURSERY_MIN_BYTES;
    vm->nursery_max = GC_NURSERY_BYTES;
    vm->remembered_set = NULL;
    vm->remembered_count = 0;
    vm->remembered_capacity = 0;
    vm->remembered_slots = NULL;
    vm->remembered_slot_count = 0;
    vm->remembered_slot_capacity = 0;
    vm->gray_stack = NULL;
    vm->gray_count = 0;
    vm->gray_capacity = 0;
    vm_clear_error(vm);

    /* Internal names that generated code calls, such as __builtin_tostring
       in string interpolation and __builtin_error for a failing `?` in
       top-level code, so a script that redefines tostring or error cannot
       change them. */
    define_native(vm, "__builtin_print", native_print, -1);
    define_native(vm, "__builtin_len", native_len, 1);
    define_native(vm, "__builtin_push", native_push, 2);
    define_native(vm, "__builtin_type", native_type, 1);
    define_native(vm, "__builtin_tostring", native_tostring, 1);
    define_native(vm, "__builtin_tonumber", native_tonumber, 1);
    define_native(vm, "__builtin_error", native_error, 1);
    define_native(vm, "__ffi_bind", native___ffi_bind, 2);

    /* Also register user-facing names as globals (no import needed) */
    define_native(vm, "print", native_print, -1);
    define_native(vm, "len", native_len, 1);
    define_native(vm, "push", native_push, 2);
    define_native(vm, "type", native_type, 1);
    define_native(vm, "tostring", native_tostring, 1);
    define_native(vm, "tonumber", native_tonumber, 1);
    define_native(vm, "Err", native_Err, -1);
    define_native(vm, "Error", native_Err, -1);

    install_stdlib(vm);
}

void vm_free(VM *vm) {
    if (!vm) return;
    for (int i = 0; i < vm->vm_tasks.count; i++) {
        vm_task_request_cancel(vm->vm_tasks.items[i]);
    }
    for (int i = 0; i < vm->vm_tasks.count; i++) {
        vm_task_join_if_needed(vm->vm_tasks.items[i]);
    }
    VMRoot *root = vm->host_roots;
    while (root) {
        VMRoot *next = root->next;
        free(root);
        root = next;
    }
    vm->host_roots = NULL;
    free_context_slots(vm);
    table_free(&vm->globals);
    table_free(&vm->strings);
    free(vm->stack);
    free(vm->frames);
    free(vm->upvalue_cache);
    free(vm->task_queue.items);
    free(vm->vm_tasks.items);
    vm_clear_module_paths(vm);
    free(vm->module_paths);
    free(vm->provided_module_name);
    free(vm->provided_module_source);
    free(vm->gray_stack);
    free(vm->int_str_cache);
    free(vm->int_str_cache_used);
    gc_free_all(vm);
    vm_clear_error(vm);
}

void vm_push(VM *vm, Value value) {
    if (!vm) return;
    ensure_stack(vm, vm->stack_size + 1);
    vm->stack[vm->stack_size++] = value;
    if (vm->stack_size > vm->stack_top) {
        vm->stack_top = vm->stack_size;
    }
}

Value vm_pop(VM *vm) {
    if (!vm || vm->stack_size == 0) return NULL_VAL;
    Value value = vm->stack[--vm->stack_size];
    vm->stack[vm->stack_size] = NULL_VAL;
    if (vm->stack_top > vm->stack_size) {
        vm->stack_top = vm->stack_size;
    }
    return value;
}

VMRoot *vm_root_value(VM *vm, Value value) {
    if (!vm) return NULL;
    VMRoot *root = (VMRoot *)malloc(sizeof(VMRoot));
    if (!root) return NULL;
    root->value = value;
    root->next = vm->host_roots;
    vm->host_roots = root;
    return root;
}

bool vm_root_set(VM *vm, VMRoot *root, Value value) {
    if (!vm || !root) return false;
    for (VMRoot *current = vm->host_roots; current; current = current->next) {
        if (current == root) {
            current->value = value;
            return true;
        }
    }
    return false;
}

Value vm_root_get(const VMRoot *root) {
    return root ? root->value : NULL_VAL;
}

void vm_unroot_value(VM *vm, VMRoot *root) {
    if (!vm || !root) return;
    VMRoot **link = &vm->host_roots;
    while (*link) {
        if (*link == root) {
            *link = root->next;
            free(root);
            return;
        }
        link = &(*link)->next;
    }
}

const char *mg_version(void) {
    return MG_VERSION_STRING;
}

int mg_version_number(void) {
    return MG_VERSION_NUMBER;
}

/* Forgets where the last error happened. */
static void clear_error_place(VM *vm) {
    set_error_text(&vm->last_error_trace, NULL, no_error_text);
    set_error_text(&vm->last_error_file, NULL, no_error_text);
    set_error_text(&vm->last_error_function, NULL, no_error_text);
    set_error_text(&vm->last_error_hint, NULL, no_error_text);
    vm->last_error_line = 0;
    vm->last_error_column = 0;
    vm->last_error_length = 0;
}

void vm_record_error(VM *vm, const char *kind, const char *format, ...) {
    if (!vm || !format) return;
    va_list args;
    va_start(args, format);
    set_error_text(&vm->last_error_message, mg_vformat(format, args),
                   error_text_out_of_memory);
    va_end(args);
    snprintf(vm->last_error_kind, sizeof(vm->last_error_kind), "%s",
             kind ? kind : "RuntimeError");
    clear_error_place(vm);
}

/* Where the instruction at `offset` of `fn` came from. */
static void instruction_place(ObjFunction *fn, int offset, int *line, int *column,
                              int *length) {
    *line = 0;
    *column = 0;
    *length = 0;
    if (fn->chunk.count <= 0 || !fn->chunk.lines) return;
    if (offset < 0) offset = 0;
    if (offset >= fn->chunk.count) offset = fn->chunk.count - 1;
    *line = fn->chunk.lines[offset];
    if (fn->chunk.columns) {
        int place = fn->chunk.columns[offset];
        *column = place & 0xFFFF;
        *length = (place >> 16) & 0x7FFF;
    }
}

/* How a function is named in a stack trace. */
static const char *trace_function_name(VM *vm, ObjFunction *fn) {
    if (!fn->name) return "<fn>";
    /* The top-level code of a file is named after the file. */
    if (fn->name == fn->source_name) return "<script>";
    return string_chars(vm, fn->name);
}

/* The interactive session whose entry is running, or NULL. Its entries are
   named after their number, so that an error can show their source. */
static MG_THREAD_LOCAL MgSession *running_session = NULL;
#define SESSION_ENTRY_NAME "<entry %d>"

/* The text of line `line` of the file at `path`, or NULL. Only for printing
   an error, so a file that is gone or changed only loses the snippet. */
static char *read_source_line(const char *path, int line) {
    if (!path || !path[0] || line <= 0) return NULL;
    int number = 0;
    const char *entry = running_session && sscanf(path, SESSION_ENTRY_NAME, &number) == 1
                            ? mg_session_source(running_session, number) : NULL;
    if (entry) {
        for (; line > 1 && *entry; line--) entry += strcspn(entry, "\n") + 1;
        return mg_format("%.*s", (int)strcspn(entry, "\r\n"), entry);
    }
    FILE *file = mg_fopen(path, "rb");
    if (!file) return NULL;
    int current = 1;
    int c;
    while (current < line && (c = fgetc(file)) != EOF) {
        if (c == '\n') current++;
    }
    if (current != line) {
        fclose(file);
        return NULL;
    }
    char buffer[401];
    int used = 0;
    while ((c = fgetc(file)) != EOF && c != '\n') {
        if (used < (int)sizeof(buffer) - 1) buffer[used++] = (char)c;
    }
    fclose(file);
    if (used > 0 && buffer[used - 1] == '\r') used--;
    buffer[used] = '\0';
    return mg_format("%s", buffer);
}

/* Prints the last runtime error: the kind and message, the line of code
   with the failing operation marked, the hint, and the calls that led
   there. */
static MG_NOINLINE void print_runtime_error(VM *vm) {
    /* Piped stdout is buffered: flush it so the script's earlier output
       comes before the error. */
    fflush(stdout);
    MgDiagnostic report;
    memset(&report, 0, sizeof(report));
    report.file = vm->last_error_file[0] ? vm->last_error_file : NULL;
    report.line = vm->last_error_line;
    report.column = vm->last_error_column;
    report.length = vm->last_error_length;
    report.message = vm->last_error_message;
    report.hint = vm->last_error_hint[0] ? vm->last_error_hint : NULL;
    char *source_line = NULL;
    if (report.file && !vm->sandboxed) {
        source_line = read_source_line(report.file, report.line);
    }
    report.source_line = source_line;
    if (!report.file) report.line = 0;
    char heading[64];
    snprintf(heading, sizeof(heading), "error[%s]", vm->last_error_kind);
    if (report.file || report.line > 0) {
        mg_diag_print(stderr, &report, heading, vm->color_errors);
    } else {
        fprintf(stderr, "%s: %s\n", heading, vm->last_error_message);
        if (report.hint) fprintf(stderr, "  = hint: %s\n", report.hint);
    }
    if (vm->frame_count > 1) fputs(vm->last_error_trace, stderr);
    free(source_line);
}

/* The calls a long trace shows. */
#define TRACE_LAST_CALLS 20
#define TRACE_FIRST_CALLS 10

/* Records a runtime error of `kind` at the instruction running now, with
   its trace, and prints it unless the VM keeps errors quiet. Takes over
   `message`. */
static MG_NOINLINE void report_runtime_error(VM *vm, const char *kind, const char *hint,
                                             char *message) {
    set_error_text(&vm->last_error_message, message, error_text_out_of_memory);
    snprintf(vm->last_error_kind, sizeof(vm->last_error_kind), "%s",
             kind && kind[0] ? kind : "RuntimeError");
    clear_error_place(vm);
    if (hint && hint[0]) {
        set_error_text(&vm->last_error_hint, mg_format("%s", hint), no_error_text);
    }

    char *trace = NULL;
    for (int i = vm->frame_count - 1; i >= 0; i--) {
        /* Deep recursion: the last calls and the first ones are enough. */
        int skipped = vm->frame_count - TRACE_LAST_CALLS - TRACE_FIRST_CALLS;
        if (skipped > 1 && i == TRACE_FIRST_CALLS + skipped - 1) {
            char *longer = mg_format("%s  ... %d more calls\n", trace ? trace : "", skipped);
            if (longer) {
                free(trace);
                trace = longer;
            }
            i = TRACE_FIRST_CALLS - 1;
        }
        CallFrame *frame = &vm->frames[i];
        ObjFunction *fn = frame->closure->function;
        int line, column, length;
        instruction_place(fn, (int)(frame->ip - fn->chunk.code - 1), &line, &column, &length);
        char *file = fn->source_name ? normalized_path_dup(string_chars(vm, fn->source_name))
                                     : NULL;
        if (i == vm->frame_count - 1) {
            vm->last_error_line = line;
            vm->last_error_column = column;
            vm->last_error_length = length;
            set_error_text(&vm->last_error_function,
                           mg_format("%s", fn->name ? string_chars(vm, fn->name) : "<fn>"),
                           no_error_text);
            if (file) set_error_text(&vm->last_error_file, mg_format("%s", file), no_error_text);
        }
        char place[32];
        if (column > 0) snprintf(place, sizeof(place), "%d:%d", line, column);
        else snprintf(place, sizeof(place), "%d", line);
        char *longer = mg_format("%s  at %s (%s:%s)\n", trace ? trace : "",
                                 trace_function_name(vm, fn), mg_display_path(file), place);
        if (longer) {
            free(trace);
            trace = longer;
        }
        free(file);
    }
    set_error_text(&vm->last_error_trace, trace, no_error_text);

    if (!vm->suppress_error_output) print_runtime_error(vm);
}

void vm_runtime_error(VM *vm, const char *format, ...) {
    if (!vm || !format) return;
    va_list args;
    va_start(args, format);
    char *message = mg_vformat(format, args);
    va_end(args);
    report_runtime_error(vm, "RuntimeError", NULL, message);
}

void vm_runtime_error_hint(VM *vm, const char *hint, const char *format, ...) {
    if (!vm || !format) return;
    va_list args;
    va_start(args, format);
    char *message = mg_vformat(format, args);
    va_end(args);
    report_runtime_error(vm, "RuntimeError", hint, message);
}

const char *vm_last_error(VM *vm) {
    return vm ? vm->last_error_message : "";
}

const char *vm_last_error_kind(VM *vm) {
    return vm ? vm->last_error_kind : "";
}

void vm_set_deadline(VM *vm, uint32_t ms_from_now) {
    if (!vm) return;
    vm->deadline_ms = monotonic_ms() + ms_from_now;
}

void vm_clear_deadline(VM *vm) {
    if (vm) vm->deadline_ms = 0;
}

void vm_request_cancel(VM *vm) {
    if (vm) MG_ATOMIC_STORE_BOOL(vm->cancel_requested, true);
}

void vm_clear_cancel(VM *vm) {
    if (vm) MG_ATOMIC_STORE_BOOL(vm->cancel_requested, false);
}

bool vm_cancel_requested(VM *vm) {
    return vm && MG_ATOMIC_LOAD_BOOL(vm->cancel_requested);
}

void vm_set_sandbox(VM *vm, bool enabled) {
    if (vm) vm->sandboxed = enabled;
}

bool vm_is_sandboxed(VM *vm) {
    return vm && vm->sandboxed;
}

void vm_set_memory_limit(VM *vm, size_t max_bytes) {
    if (!vm) return;
    vm->memory_limit = max_bytes;
    vm->memory_limit_crossed = max_bytes != 0 && vm->bytes_allocated > max_bytes;
    /* A collection can keep what native code made since the last one, so a
       nursery of at most an eighth of the limit keeps that from reading as
       live memory. */
    size_t nursery = max_bytes / 8;
    if (max_bytes == 0 || nursery > GC_NURSERY_BYTES) nursery = GC_NURSERY_BYTES;
    if (nursery < (size_t)64 * 1024) nursery = (size_t)64 * 1024;
    vm->nursery_max = nursery;
    vm->nursery_limit = gc_nursery_limit(vm);
}

void vm_clear_memory_limit(VM *vm) {
    vm_set_memory_limit(vm, 0);
}

const char *vm_last_error_trace(VM *vm) {
    return vm ? vm->last_error_trace : "";
}

int vm_last_error_line(VM *vm) {
    return vm ? vm->last_error_line : 0;
}

int vm_last_error_column(VM *vm) {
    return vm ? vm->last_error_column : 0;
}

const char *vm_last_error_hint(VM *vm) {
    return vm ? vm->last_error_hint : "";
}

int vm_compile_error_count(VM *vm) {
    return vm ? vm->compile_error_count : 0;
}

static const char *text_or_empty(const char *text) {
    return text ? text : "";
}

bool vm_compile_error(VM *vm, int index, MgCompileError *out) {
    if (!vm || !out || index < 0 || index >= vm->compile_error_count) return false;
    const MgDiagnostic *d = &vm->compile_errors[index];
    out->file = text_or_empty(d->file);
    out->line = d->line;
    out->column = d->column;
    out->length = d->length;
    out->message = text_or_empty(d->message);
    out->label = text_or_empty(d->label);
    out->hint = text_or_empty(d->hint);
    out->related_file = text_or_empty(d->related_file);
    out->related_line = d->related_file ? d->related_line : 0;
    out->related_column = d->related_file ? d->related_column : 0;
    out->related_length = d->related_file ? d->related_length : 0;
    out->related_label = text_or_empty(d->related_label);
    return true;
}

const char *vm_last_error_file(VM *vm) {
    return vm ? vm->last_error_file : "";
}

const char *vm_last_error_function(VM *vm) {
    return vm ? vm->last_error_function : "";
}

void vm_clear_error(VM *vm) {
    if (!vm) return;
    set_error_text(&vm->last_error_message, NULL, no_error_text);
    vm->last_error_kind[0] = '\0';
    clear_error_place(vm);
    mg_diag_free(vm->compile_errors, vm->compile_error_count);
    vm->compile_errors = NULL;
    vm->compile_error_count = 0;
    vm->memory_limit_reported = false;
}

/* Grows the stack to hold at least `needed` values, moving the frame and
   open upvalue pointers into the new block. */
static inline void ensure_stack(VM *vm, int needed) {
    if (!vm || needed <= 0) return;
    if (vm->stack_capacity >= needed) return;
    int old_capacity = vm->stack_capacity;
    int new_capacity = old_capacity > 0 ? old_capacity : STACK_INIT_SIZE;
    while (new_capacity < needed) {
        if (new_capacity > INT32_MAX / 2) {
            mg_fatal("VM stack is too large.");
        }
        new_capacity *= 2;
    }

    Value *old_stack = vm->stack;
    bool is_coroutine_stack =
        vm->current_coroutine && vm->current_coroutine->stack == old_stack;
    uintptr_t old_begin = (uintptr_t)old_stack;
    uintptr_t old_end = old_begin + sizeof(Value) * (size_t)old_capacity;
    Value *new_stack = realloc(old_stack, sizeof(Value) * (size_t)new_capacity);
    if (!new_stack) {
        mg_fatal("Out of memory growing VM stack.");
    }

    if (new_stack != old_stack) {
        uintptr_t new_begin = (uintptr_t)new_stack;
        for (int i = 0; i < vm->frame_count; i++) {
            uintptr_t slot = (uintptr_t)vm->frames[i].slots;
            if (slot >= old_begin && slot < old_end) {
                vm->frames[i].slots =
                    (Value *)(new_begin + (slot - old_begin));
            }
        }
        for (ObjUpvalue *upvalue = vm->open_upvalues; upvalue; upvalue = upvalue->next) {
            uintptr_t location = (uintptr_t)upvalue->location;
            if (location >= old_begin && location < old_end) {
                upvalue->location =
                    (Value *)(new_begin + (location - old_begin));
            }
        }
    }
    if (is_coroutine_stack) {
        vm->current_coroutine->stack = new_stack;
        vm->current_coroutine->stack_capacity = new_capacity;
        vm_track_allocation(vm, sizeof(Value) * (size_t)(new_capacity - old_capacity));
    }
    vm->stack = new_stack;
    vm->stack_capacity = new_capacity;
    for (int i = old_capacity; i < new_capacity; i++) {
        vm->stack[i] = NULL_VAL;
    }
}

/* Makes room for another call. Returns false, with the error set, when too
   many are running already. */
static MG_NOINLINE bool grow_frames(VM *vm) {
    if (vm->frame_count >= MAX_CALL_FRAMES) {
        stack_overflow_error(vm);
        return false;
    }
    int capacity = vm->frame_capacity * 2;
    if (capacity > MAX_CALL_FRAMES) capacity = MAX_CALL_FRAMES;
    ObjCoroutine *co = vm->current_coroutine;
    bool owned = co && co->frames == vm->frames;
    vm->frames = (CallFrame *)mg_xrealloc(vm->frames, sizeof(CallFrame) * (size_t)capacity);
    if (owned) {
        co->frames = vm->frames;
        co->frame_capacity = capacity;
        vm_track_allocation(vm, sizeof(CallFrame) * (size_t)(capacity - vm->frame_capacity));
    }
    vm->frame_capacity = capacity;
    return true;
}

/* The entry of a global, or NULL. A name keeps the index of its entry, which
   is right until the table grows. The index is always in range, since the
   table never shrinks, and it is never empty, since the library is in it. */
static inline TableEntry *global_entry(VM *vm, ObjString *name) {
    TableEntry *entry = &vm->globals.entries[name->global_slot];
    if (__builtin_expect(entry->key == name, 1)) return entry;
    return table_find_global(&vm->globals, name);
}

static inline void clear_stack_range(VM *vm, int from, int to) {
    if (from < 0) from = 0;
    if (to > vm->stack_capacity) to = vm->stack_capacity;
    for (int i = from; i < to; i++) {
        vm->stack[i] = NULL_VAL;
    }
}


/* The key is nearly always the very string the dict holds, so that is tried
   before the full search. */
static MG_NOINLINE bool dict_get_field_slow(ObjDict *dict, ObjString *key, Value *out) {
    DictEntry *entry = NULL;
    if (dict->capacity == 0) {
        for (int i = 0; i < dict->entry_count; i++) {
            if (dict->entries[i].key == OBJ_VAL(key)) {
                entry = &dict->entries[i];
                break;
            }
        }
    } else if (key->hash != 0) {
        int32_t slot = dict_index(dict)[key->hash & (uint32_t)(dict->capacity - 1)];
        if (slot > 0 && dict->entries[slot - 1].key == OBJ_VAL(key)) {
            entry = &dict->entries[slot - 1];
        }
    }
    if (!entry) entry = dict_find_entry(dict, key);
    if (!entry) return false;
    dict_remember(dict, (int)(entry - dict->entries));
    *out = entry->value;
    return true;
}

static MG_ALWAYS_INLINE const Value *dict_recent_value(const ObjDict *dict, const ObjString *key) {
    const DictEntry *entry = &dict->entries[dict->recent[0]];
    if (__builtin_expect(entry->key == OBJ_VAL(key), 1)) return &entry->value;
    entry = &dict->entries[dict->recent[1]];
    if (__builtin_expect(entry->key == OBJ_VAL(key), 1)) return &entry->value;
    return NULL;
}

/* The value of a text key, for field names and other keys that code tends to
   use again and again. */
static MG_ALWAYS_INLINE bool dict_get_field(ObjDict *dict, ObjString *key, Value *out) {
    const Value *recent = dict_recent_value(dict, key);
    if (__builtin_expect(recent != NULL, 1)) {
        *out = *recent;
        return true;
    }
    return dict_get_field_slow(dict, key, out);
}

typedef enum {
    LOCAL_FIELD_UPDATE_OK,
    LOCAL_FIELD_UPDATE_PROPAGATE,
    LOCAL_FIELD_UPDATE_RUNTIME_ERROR
} LocalFieldUpdateResult;

static MG_NOINLINE LocalFieldUpdateResult local_field_prop_update_slow(
    VM *vm, Value obj, ObjString *name, Value lhs,
    bool subtract, bool allow_concat, Value *result, Value *error) {
    Value rhs = NULL_VAL;
    if (IS_DICT(obj)) {
        if (!dict_get_field(AS_DICT(obj), name, &rhs)) {
            *error = missing_key_value(vm, OBJ_VAL(name));
            goto propagate;
        }
    } else if (IS_INSTANCE(obj)) {
        ObjInstance *instance = AS_INSTANCE(obj);
        ObjStruct *klass = instance->klass;
        uint32_t cache_slot =
            (((uint32_t)(uintptr_t)klass) ^
             ((uint32_t)(uintptr_t)name >> 4)) &
            (FIELD_IC_SIZE - 1);
        FieldICEntry *ic = &vm->field_ic[cache_slot];
        if (ic->klass == klass && ic->name == name) {
            rhs = instance->fields[ic->index];
        } else {
            Value index_value;
            if (!table_get(&klass->field_index, name, &index_value)) {
                *error = missing_field_value(vm, klass, name);
                goto propagate;
            }
            int index = (int)AS_NUMBER(index_value);
            ic->klass = klass;
            ic->name = name;
            ic->index = index;
            rhs = instance->fields[index];
        }
    } else {
        *error = no_fields_value(vm, obj, name);
        goto propagate;
    }

    if (IS_NUMERIC(lhs) && IS_NUMERIC(rhs)) {
        double left = AS_NUMBER(lhs);
        double right = AS_NUMBER(rhs);
        *result = NUMBER_VAL(subtract ? left - right : left + right);
        return LOCAL_FIELD_UPDATE_OK;
    }
    if (allow_concat && IS_OBJ(lhs) && IS_OBJ(rhs) &&
        AS_OBJ(lhs)->type == OBJ_STRING &&
        AS_OBJ(rhs)->type == OBJ_STRING) {
        ObjString *joined =
            concat_strings(vm, AS_STRING(lhs), AS_STRING(rhs));
        if (!joined) return LOCAL_FIELD_UPDATE_RUNTIME_ERROR;
        *result = OBJ_VAL(joined);
        return LOCAL_FIELD_UPDATE_OK;
    }

    operand_type_error(vm, false, lhs, rhs);
    return LOCAL_FIELD_UPDATE_RUNTIME_ERROR;

propagate:
    *result = NULL_VAL;
    return LOCAL_FIELD_UPDATE_PROPAGATE;
}

/* Room for what runs while a coroutine or a host call has the VM: the saved
   context, and the values a coroutine gives. They are too large for the C
   stack, where nested calls would add up, so they are kept for reuse. */
typedef struct ContextSlot {
    SavedVMContext saved;        /* first, so that a saved context is its slot */
    Value produced[256];
    int produced_count;
    /* For a coroutine that runs in its caller's dispatch loop: where the
       caller wants the results of coroutine.resume. */
    bool in_loop;
    int result_base;
    int results_wanted;
    /* The caller's settings while a coroutine runs. */
    bool suppress_error_output;
    bool collect_returns;
    /* The stack and frames of a host call, kept for the next one. */
    Value *stack;
    int stack_capacity;
    CallFrame *frames;
    int frame_capacity;
    struct ContextSlot *next_free;
} ContextSlot;

static ContextSlot *take_context_slot(VM *vm) {
    ContextSlot *slot = vm->free_contexts;
    if (slot) {
        vm->free_contexts = slot->next_free;
    } else {
        slot = (ContextSlot *)mg_xmalloc(sizeof(ContextSlot));
        slot->stack = NULL;
        slot->stack_capacity = 0;
        slot->frames = NULL;
        slot->frame_capacity = 0;
    }
    slot->produced_count = 0;
    slot->in_loop = false;
    return slot;
}

static void give_back_context_slot(VM *vm, ContextSlot *slot) {
    slot->next_free = vm->free_contexts;
    vm->free_contexts = slot;
}

static void free_context_slots(VM *vm) {
    while (vm->free_contexts) {
        ContextSlot *next = vm->free_contexts->next_free;
        free(vm->free_contexts->stack);
        free(vm->free_contexts->frames);
        free(vm->free_contexts);
        vm->free_contexts = next;
    }
}

/* Most switches move at most one value, for which a call to memcpy costs more
   than the copy. */
static inline void copy_values(Value *to, const Value *from, int count) {
    if (count > 0) to[0] = from[0];
    if (count > 1) memcpy(to + 1, from + 1, sizeof(Value) * (size_t)(count - 1));
}

/* The stack and the calls of the running code. */
static inline void save_calls(VM *vm, SavedVMContext *ctx) {
    ctx->stack = vm->stack;
    ctx->stack_capacity = vm->stack_capacity;
    ctx->stack_size = vm->stack_size;
    ctx->stack_top = vm->stack_top;
    ctx->frames = vm->frames;
    ctx->frame_capacity = vm->frame_capacity;
    ctx->frame_count = vm->frame_count;
    ctx->open_upvalues = vm->open_upvalues;
    ctx->current_coroutine = vm->current_coroutine;
    ctx->next = vm->saved_contexts;
}

static inline void restore_calls(VM *vm, const SavedVMContext *ctx) {
    vm->stack = ctx->stack;
    vm->stack_capacity = ctx->stack_capacity;
    vm->stack_size = ctx->stack_size;
    vm->stack_top = ctx->stack_top;
    vm->frames = ctx->frames;
    vm->frame_capacity = ctx->frame_capacity;
    vm->frame_count = ctx->frame_count;
    vm->open_upvalues = ctx->open_upvalues;
    vm->current_coroutine = ctx->current_coroutine;
}

/* The values on their way from a native function or a coroutine as well, for
   C code that starts another run in the middle of one. */
static void save_vm_context(VM *vm, SavedVMContext *ctx) {
    save_calls(vm, ctx);
    ctx->yield_requested = vm->yield_requested;
    ctx->yield_count = vm->yield_count;
    copy_values(ctx->yield_values, vm->yield_values, ctx->yield_count);
    ctx->native_return_count = vm->native_return_count;
    copy_values(ctx->native_return_values, vm->native_return_values, ctx->native_return_count);
}

static void restore_vm_context(VM *vm, SavedVMContext *ctx) {
    restore_calls(vm, ctx);
    vm->yield_requested = ctx->yield_requested;
    vm->yield_count = ctx->yield_count;
    copy_values(vm->yield_values, ctx->yield_values, vm->yield_count);
    vm->native_return_count = ctx->native_return_count;
    copy_values(vm->native_return_values, ctx->native_return_values, vm->native_return_count);
}

/* Returns the frame the coroutine goes on in. */
static inline CallFrame *load_coroutine_context(VM *vm, ObjCoroutine *co) {
    CallFrame *running = &co->frames[co->frame_count - 1];
    vm->stack = co->stack;
    vm->stack_capacity = co->stack_capacity;
    vm->stack_size = co->stack_size;
    vm->stack_top = co->stack_top;
    vm->frames = co->frames;
    vm->frame_capacity = co->frame_capacity;
    vm->frame_count = co->frame_count;
    co->frame_count = 0;  /* while it runs, its calls are the VM's */
    vm->open_upvalues = co->open_upvalues;
    vm->current_coroutine = co;
    vm->yield_requested = false;
    vm->yield_count = 0;
    vm->native_return_count = 0;
    return running;
}

static void save_coroutine_context(VM *vm, ObjCoroutine *co) {
    co->stack = vm->stack;
    co->stack_capacity = vm->stack_capacity;
    co->stack_size = vm->stack_size;
    co->stack_top = vm->stack_top;
    co->frames = vm->frames;
    co->frame_capacity = vm->frame_capacity;
    co->frame_count = vm->frame_count;
    co->open_upvalues = vm->open_upvalues;
    if (((Obj *)co)->is_old) {
        /* A suspended coroutine owns its saved stack and open upvalues. Treat
           the whole snapshot as an old-to-young mutation so the next minor
           collection scans it. */
        remembered_set_add(vm, (Obj *)co);
    }
}

static void start_coroutine_context(VM *vm, ObjCoroutine *co) {
    ObjFunction *function = co->closure->function;
    int reg_need = function->reg_count > 0 ? function->reg_count : MAX_REGISTERS;
    if (co->frame_capacity == 0) {
        co->frame_capacity = 2;
        co->frames = (CallFrame *)mg_xmalloc(sizeof(CallFrame) * 2);
        vm_track_allocation(vm, sizeof(CallFrame) * 2);
    }
    co->stack[0] = OBJ_VAL(co->closure);
    co->stack_size = reg_need;
    co->stack_top = reg_need;
    co->frame_count = 1;
    co->open_upvalues = NULL;
    co->frames[0].closure = co->closure;
    co->frames[0].ip = function->chunk.code;
    co->frames[0].slots = co->stack;
    co->frames[0].expected_returns = BOTTOM_FRAME;
    co->frames[0].caller_stack_top = 0;
}

static const char *coroutine_state_name(CoroutineState state) {
    switch (state) {
        case COROUTINE_NEW: return "new";
        case COROUTINE_RUNNING: return "running";
        case COROUTINE_SUSPENDED: return "suspended";
        case COROUTINE_DEAD: return "dead";
    }
    return "unknown";
}

static Value native_coroutine_create(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) {
        return arity_error_value(vm, "coroutine.create", 1, 1, arg_count,
                                 "coroutine.create(fn() ... end)");
    }
    if (!IS_CLOSURE(args[0])) {
        return argument_type_value(vm, "coroutine.create", wanted_function(args[0]), args[0]);
    }
    ObjCoroutine *co = new_coroutine(vm, AS_CLOSURE(args[0]));
    return OBJ_VAL(co);
}

static Value native_coroutine_yield(VM *vm, int arg_count, Value *args) {
    if (!vm->current_coroutine || vm->current_coroutine->state != COROUTINE_RUNNING) {
        return make_error_value(vm, "StateError", "coroutine.yield() was called outside a "
                                "coroutine.", "Call it inside the function given to "
                                "coroutine.create().");
    }
    int count = arg_count > 256 ? 256 : arg_count;
    vm->yield_count = count;
    for (int i = 0; i < count; i++) {
        vm->yield_values[i] = args[i];
    }
    vm->yield_requested = true;
    return NULL_VAL;
}

static Value native_coroutine_status(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) {
        return arity_error_value(vm, "coroutine.status", 1, 1, arg_count, "coroutine.status(co)");
    }
    if (!IS_COROUTINE(args[0])) {
        return argument_type_value(vm, "coroutine.status", "a coroutine", args[0]);
    }
    const char *status = coroutine_state_name(AS_COROUTINE(args[0])->state);
    return OBJ_VAL(copy_string(vm, status, (int)strlen(status)));
}

static const char coroutine_depth_message[] =
    "More than %d coroutines are running inside each other.";

/* Gives the VM to a new or suspended coroutine, once the caller's context is in
   `slot`, and returns the frame it goes on in. stop_coroutine() is the other
   half. */
static inline CallFrame *start_coroutine(VM *vm, ObjCoroutine *co, ContextSlot *slot,
                                         bool suppress_errors) {
    if (co->state == COROUTINE_NEW) start_coroutine_context(vm, co);
    vm->saved_contexts = &slot->saved;
    vm->coroutine_depth++;
    co->state = COROUTINE_RUNNING;
    CallFrame *running = load_coroutine_context(vm, co);
    slot->suppress_error_output = vm->suppress_error_output;
    slot->collect_returns = vm->collect_returns;
    if (suppress_errors) vm->suppress_error_output = true;
    vm->collect_returns = false;
    return running;
}

/* Keeps the running coroutine's context for its next resume, or ends it. The
   caller's context has to be restored next. */
static inline void stop_coroutine(VM *vm, ContextSlot *slot, CoroutineState state) {
    ObjCoroutine *co = vm->current_coroutine;
    if (state == COROUTINE_DEAD) close_upvalues(vm, vm->stack);
    save_coroutine_context(vm, co);
    co->state = state;
    if (state == COROUTINE_DEAD) {
        co->stack_top = 0;
        co->stack_size = 0;
        co->frame_count = 0;
        co->open_upvalues = NULL;
    }
    vm->collect_returns = slot->collect_returns;
    vm->suppress_error_output = slot->suppress_error_output;
    vm->coroutine_depth--;
    vm->saved_contexts = slot->saved.next;
}

/* Runs a new or suspended coroutine until it yields, returns or fails, in a
   dispatch loop of its own. Its yielded or returned values go to
   slot->produced. With `suppress_errors`, a runtime error is not printed; its
   message is copied to *error (heap) either way. */
static InterpretResult run_coroutine(VM *vm, ObjCoroutine *co, bool suppress_errors,
                                     ContextSlot *slot, char **error) {
    save_vm_context(vm, &slot->saved);
    start_coroutine(vm, co, slot, suppress_errors);
    InterpretResult result = vm_execute(vm);
    *error = NULL;
    if (result == INTERPRET_RUNTIME_ERROR) {
        *error = mg_format("%s", vm->last_error_message);
    }
    slot->produced_count = vm->yield_count;
    copy_values(slot->produced, vm->yield_values, slot->produced_count);
    stop_coroutine(vm, slot, result == INTERPRET_YIELD ? COROUTINE_SUSPENDED : COROUTINE_DEAD);
    restore_vm_context(vm, &slot->saved);
    return result;
}

/* Turns the error that stopped a coroutine into an error value for the code
   that resumed it. Frees `message`. */
static Value coroutine_failure_value(VM *vm, char *message) {
    char kind[sizeof(vm->last_error_kind)];
    snprintf(kind, sizeof(kind), "%s",
             vm->last_error_kind[0] ? vm->last_error_kind : "RuntimeError");
    vm_clear_error(vm);
    Value failure = make_error_value(vm, kind,
                                     message && message[0] ? message : "The coroutine failed.",
                                     "Call its function directly to see where it fails.");
    free(message);
    return failure;
}

/* The dispatch loop resumes a coroutine itself, without a second loop on the C
   stack: it changes to the coroutine's context, and back when the coroutine
   yields, returns or fails. This gives the coroutine to enter, or NULL when
   native_coroutine_resume() has to report an error. */
static inline ObjCoroutine *coroutine_to_enter(VM *vm, int arg_count, const Value *args) {
    if (arg_count != 1 || !IS_COROUTINE(args[0])) return NULL;
    ObjCoroutine *co = AS_COROUTINE(args[0]);
    bool can_run = co->state == COROUTINE_SUSPENDED || co->state == COROUTINE_NEW;
    return can_run && vm->coroutine_depth < MG_MAX_COROUTINE_DEPTH ? co : NULL;
}

static MG_NOINLINE CallFrame *enter_coroutine(VM *vm, ObjCoroutine *co, int result_base,
                                              int results_wanted) {
    ContextSlot *slot = take_context_slot(vm);
    slot->in_loop = true;
    slot->result_base = result_base;
    slot->results_wanted = results_wanted;
    /* Between two instructions no values are on their way. */
    slot->saved.yield_requested = false;
    slot->saved.yield_count = 0;
    slot->saved.native_return_count = 0;
    save_calls(vm, &slot->saved);
    return start_coroutine(vm, co, slot, true);
}

/* The context the running coroutine was entered from, if the same dispatch
   loop entered it; otherwise NULL. */
static inline ContextSlot *entered_in_loop(VM *vm) {
    ContextSlot *slot = (ContextSlot *)vm->saved_contexts;
    return slot && slot->in_loop ? slot : NULL;
}

/* Goes back from a coroutine entered in the loop, and gives the caller the
   `count` values it yielded or returned, or true for none. Like
   enter_coroutine(), it returns the frame to go on in, so that the loop does
   not wait for the pointers it has just stored in the VM. */
static MG_NOINLINE CallFrame *leave_coroutine(VM *vm, ContextSlot *slot, CoroutineState state,
                                              const Value *values, int count) {
    int wanted = slot->results_wanted;
    CallFrame *caller = &slot->saved.frames[slot->saved.frame_count - 1];
    Value *results = caller->slots + slot->result_base;
    for (int i = 0; i < wanted; i++) {
        results[i] = i < count ? values[i] : NULL_VAL;
    }
    if (count == 0 && wanted > 0) results[0] = TRUE_VAL;
    stop_coroutine(vm, slot, state);
    restore_calls(vm, &slot->saved);
    vm->yield_requested = false;
    vm->yield_count = 0;
    give_back_context_slot(vm, slot);
    return caller;
}

/* The same for one that failed: the caller gets null and the error. */
static void leave_failed_coroutine(VM *vm, ContextSlot *slot) {
    char *message = mg_format("%s", vm->last_error_message);
    int wanted = slot->results_wanted;
    int base = slot->result_base;
    leave_coroutine(vm, slot, COROUTINE_DEAD, NULL, 0);
    Value failure = coroutine_failure_value(vm, message);
    Value *results = vm->frames[vm->frame_count - 1].slots + base;
    if (wanted > 0) results[0] = NULL_VAL;
    if (wanted > 1) results[1] = failure;
}

static Value native_coroutine_resume(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) {
        return arity_error_value(vm, "coroutine.resume", 1, 1, arg_count, "coroutine.resume(co)");
    }
    if (!IS_COROUTINE(args[0])) {
        return argument_type_value(vm, "coroutine.resume", "a coroutine", args[0]);
    }
    ObjCoroutine *co = AS_COROUTINE(args[0]);
    if (co->state == COROUTINE_DEAD) {
        return make_error_value(vm, "StateError", "This coroutine has finished.",
                                "Start a new one with coroutine.create().");
    }
    if (co->state == COROUTINE_RUNNING) {
        return make_error_value(vm, "StateError", "This coroutine is already running.",
                                "A coroutine cannot resume itself.");
    }
    if (vm->coroutine_depth >= MG_MAX_COROUTINE_DEPTH) {
        char message[96];
        snprintf(message, sizeof(message), coroutine_depth_message, MG_MAX_COROUTINE_DEPTH);
        return make_error_value(vm, "StateError", message,
                                "Let a coroutine yield or finish before resuming another one "
                                "inside it.");
    }

    ContextSlot *slot = take_context_slot(vm);
    char *coroutine_error = NULL;
    InterpretResult result = run_coroutine(vm, co, true, slot, &coroutine_error);

    if (result == INTERPRET_YIELD || result == INTERPRET_OK) {
        free(coroutine_error);
        int count = slot->produced_count;
        vm->native_return_count = count;
        copy_values(vm->native_return_values, slot->produced, count);
        give_back_context_slot(vm, slot);
        return count == 0 ? TRUE_VAL : vm->native_return_values[0];
    }
    give_back_context_slot(vm, slot);
    return coroutine_failure_value(vm, coroutine_error);
}

/* The remainder when `value` is a whole number from 1 to INT32_MAX, which can be
   divided, and `divisor` is above 0. It is false for anything else, also for a
   value that is not a double: that is a NaN, which converts to no such number. */
static MG_ALWAYS_INLINE bool quick_remainder(Value value, int divisor, int32_t *remainder) {
    double number = AS_DOUBLE(value);
#if defined(__SSE2__)
    /* Out of range this gives INT_MIN, where a cast in C is undefined. */
    int32_t whole = _mm_cvttsd_si32(_mm_set_sd(number));
#else
    int32_t whole = number >= 1 && number <= (double)INT32_MAX ? (int32_t)number : 0;
#endif
    if (__builtin_expect(whole <= 0, 0)) return false;
    if (__builtin_expect((double)whole != number, 0)) return false;
#if defined(__SIZEOF_INT128__) && __SIZEOF_INT128__ >= 16
    if (__builtin_expect((uint32_t)divisor - 1 < 16, 1)) {
        uint64_t low = fastmod_reciprocal[divisor] * (uint64_t)(uint32_t)whole;
        *remainder = (int32_t)(((unsigned __int128)low * (uint32_t)divisor) >> 64);
        return true;
    }
#endif
    if (divisor <= 0) return false;
    *remainder = whole % divisor;
    return true;
}

static inline double number_mod_i(double a, int b) {
    int32_t remainder;
    if (quick_remainder(NUMBER_VAL(a), b, &remainder)) return (double)remainder;
    return fmod(a, (double)b);
}

/* fmod works bit by bit, so whole numbers are divided when both are exact. A
   zero keeps its sign in fmod, and is left to it. */
static inline double number_mod(double a, double b) {
    if (a >= 1.0 && a <= 9007199254740992.0 && b >= 1.0 && b <= 9007199254740992.0) {
        int64_t whole = (int64_t)a;
        int64_t divisor = (int64_t)b;
        if ((double)whole == a && (double)divisor == b) {
            /* Many CPUs divide 32 bits much faster than 64. */
            if (((whole | divisor) >> 32) == 0) {
                return (double)((uint32_t)whole % (uint32_t)divisor);
            }
            return (double)(whole % divisor);
        }
    }
    return fmod(a, b);
}

static inline Value int_or_number(long long value) {
    if (__builtin_expect(value >= INT32_MIN && value <= INT32_MAX, 1)) {
        return INT_VAL((int32_t)value);
    }
    return NUMBER_VAL((double)value);
}

/* ========================================================================
 * Range loops
 *
 * A range loop's FORLOOP is at the bottom of the loop: it counts, and jumps
 * back to the body while the range lasts. The loop variable is R[A], so the
 * body can set it; the loop then counts on from the value it was given.
 * ======================================================================== */
static MG_NOINLINE void range_variable_error(VM *vm, Value value) {
    char what[128];
    describe_value(vm, value, what, sizeof(what));
    vm_runtime_error(vm, "A range loop's variable must stay a number, but got %s.", what);
}

/* A plain range loop's test once the body has set the loop variable to a
   number of another kind than the loop counts with. Returns 1 to run the
   body again, 0 to leave the loop, -1 after an error. */
static MG_NOINLINE int range_loop_advance(VM *vm, Value *regs, bool inclusive) {
    if (!IS_NUMERIC(regs[0])) {
        range_variable_error(vm, regs[0]);
        return -1;
    }
    double next = AS_NUMBER(regs[0]) + 1.0;
    double end = AS_NUMBER(regs[1]);
    if (!(next < end || (inclusive && next == end))) return 0;
    regs[0] = NUMBER_VAL(next);
    return 1;
}

static bool whole_int32(double value) {
    return value >= (double)INT32_MIN && value <= (double)INT32_MAX &&
           value == (double)(int32_t)value;
}

/* How many values start + k * step a range with a fractional step covers.
   Rounding in the division is allowed for, so 0..1 step 0.1 has 10 values
   and 0..=1 step 0.1 has 11, the last of them 1, as written. */
static double range_step_count(double start, double end, double step, bool inclusive) {
    if (isinf(step)) {
        bool first = step > 0 ? start < end : start > end;
        return (first || (inclusive && start == end)) ? 1.0 : 0.0;
    }
    double n = (end - start) / step;
    double err = (fabs(start) + fabs(end) + fabs(end - start)) / fabs(step) * DBL_EPSILON;
    if (err > 0.5) err = 0.5;
    if (inclusive) {
        if (!(n >= 0)) return 0.0;
        return floor(n + err) + 1.0;
    }
    if (!(n > 0)) return 0.0;
    n = n < 1.0 ? 0.0 : floor(n - err);
    double next = (n + 1.0) * step + start;
    if (step > 0 ? next < end : next > end) n += 1.0;
    return n + 1.0;
}

/* FORPREP_STEP: checks a range's bounds and step and sets the loop up. A
   whole-number range counts in R[A] by the int step in R[A+2], and keeps
   the inclusive flag in R[A+3]. A fractional one keeps its start in R[A+3]
   and its number of values in R[A+4], and works each value out from its
   position, so the steps do not add up rounding. Returns 1 to run the
   body, 0 to skip the loop, -1 after an error. */
static MG_NOINLINE int range_step_prepare(VM *vm, Value *regs) {
    Value start = regs[0];
    Value end = regs[1];
    Value step = regs[2];
    bool inclusive = AS_BOOL(regs[3]);
    if (!IS_NUMERIC(start) || !IS_NUMERIC(end)) {
        range_bounds_error(vm, start, end);
        return -1;
    }
    if (!IS_NUMERIC(step)) {
        char what[128];
        describe_value(vm, step, what, sizeof(what));
        vm_runtime_error(vm, "A range step must be a number, but got %s.", what);
        return -1;
    }
    double first = AS_NUMBER(start);
    double last = AS_NUMBER(end);
    double by = AS_NUMBER(step);
    if (by != by) {
        vm_runtime_error(vm, "A range step cannot be NaN.");
        return -1;
    }
    if (by == 0) {
        vm_runtime_error_hint(vm, "The loop would never end.", "A range step cannot be 0.");
        return -1;
    }
    if (whole_int32(first) && whole_int32(last) && whole_int32(by)) {
        regs[0] = INT_VAL((int32_t)first);
        regs[1] = INT_VAL((int32_t)last);
        regs[2] = INT_VAL((int32_t)by);
        regs[4] = NULL_VAL;
        return (by > 0 ? first < last : first > last) || (inclusive && first == last);
    }
    /* The step must be at least the distance between two numbers of this
       size, or some steps would not move. */
    double largest = isinf(last) || fabs(first) > fabs(last) ? fabs(first) : fabs(last);
    if (last != last || !isfinite(first) || largest - nextafter(largest, 0) > fabs(by)) {
        char number[48];
        char step_text[48];
        format_number(number, sizeof(number), !isfinite(first) || largest == fabs(first) ? first
                                                                                        : last);
        format_number(step_text, sizeof(step_text), by);
        vm_runtime_error(vm, "A range cannot count with the number %s in steps of %s.", number,
                         step_text);
        return -1;
    }
    double count = range_step_count(first, last, by, inclusive);
    if (!(count >= 1.0)) return 0;
    regs[0] = NUMBER_VAL(first);
    regs[1] = NUMBER_VAL(last);
    regs[2] = NUMBER_VAL(by);
    regs[3] = NUMBER_VAL(first);
    regs[4] = NUMBER_VAL(count);
    return 1;
}

/* FORLOOP_STEP outside whole numbers: a fractional range, or a whole one
   whose variable the body set to a fraction. Returns 1 to run the body
   again, 0 to leave the loop, -1 after an error. */
static MG_NOINLINE int range_step_advance(VM *vm, Value *regs) {
    if (!IS_NUMERIC(regs[0])) {
        range_variable_error(vm, regs[0]);
        return -1;
    }
    double value = AS_NUMBER(regs[0]);
    double step = AS_NUMBER(regs[2]);
    double end = AS_NUMBER(regs[1]);
    double next;
    if (IS_BOOL(regs[3])) {
        next = value + step;
        if (!((step > 0 ? next < end : next > end) || (AS_BOOL(regs[3]) && next == end))) {
            return 0;
        }
    } else {
        double start = AS_DOUBLE(regs[3]);
        double position = round((value - start) / step) + 1.0;
        if (!(position < AS_DOUBLE(regs[4]))) return 0;
        next = start + position * step;
        if (step > 0 ? next > end : next < end) next = end;
    }
    regs[0] = NUMBER_VAL(next);
    return 1;
}

/* == for two registers that are not both doubles. */
static MG_ALWAYS_INLINE bool registers_equal(Value a, Value b) {
    if (a == b) return !IS_NAN_NUMBER(a);
    return ((IS_NUMERIC(a) && IS_NUMERIC(b)) || (IS_STRING(a) && IS_STRING(b))) &&
           values_equal(a, b);
}

static MG_ALWAYS_INLINE bool numeric_multiply_values(Value left, Value right,
                                                      Value *result) {
    if (__builtin_expect(IS_NUMBER(left) && IS_NUMBER(right), 1)) {
        *result = NUMBER_VAL(AS_DOUBLE(left) * AS_DOUBLE(right));
        return true;
    }
    if (IS_INT(left) && IS_INT(right)) {
        *result = int_or_number((long long)AS_INT(left) *
                                (long long)AS_INT(right));
        return true;
    }
    if (IS_NUMERIC(left) && IS_NUMERIC(right)) {
        *result = NUMBER_VAL(AS_NUMBER(left) * AS_NUMBER(right));
        return true;
    }
    return false;
}

static MG_ALWAYS_INLINE bool numeric_sum_greater(Value left, Value right,
                                                  int immediate,
                                                  bool inclusive,
                                                  bool *result) {
    double sum_of_doubles = AS_DOUBLE(left) + AS_DOUBLE(right);
    if (__builtin_expect(sum_of_doubles == sum_of_doubles, 1)) {
        double sum = sum_of_doubles;
        *result = inclusive ? sum >= (double)immediate
                            : sum > (double)immediate;
        return true;
    }
    if (IS_INT(left) && IS_INT(right)) {
        long long sum = (long long)AS_INT(left) + (long long)AS_INT(right);
        *result = inclusive ? sum >= (long long)immediate
                            : sum > (long long)immediate;
        return true;
    }
    if (IS_NUMERIC(left) && IS_NUMERIC(right)) {
        double sum = AS_NUMBER(left) + AS_NUMBER(right);
        *result = inclusive ? sum >= (double)immediate
                            : sum > (double)immediate;
        return true;
    }
    return false;
}

/* Capture an upvalue with direct-mapped cache. The cache is shared by every
   stack, so an entry counts only if it is for this very variable. */
static ObjUpvalue *capture_upvalue(VM *vm, Value *local) {
    /* Compute stack slot index for cache lookup */
    int slot_idx = (int)(local - vm->stack);

    /* Check cache first (O(1)) */
    if (slot_idx >= 0 && slot_idx < vm->upvalue_cache_capacity) {
        ObjUpvalue *cached = vm->upvalue_cache[slot_idx];
        if (cached && cached->location == local) {
            return cached;
        }
    }

    /* Cache miss: fall back to linked list walk */
    ObjUpvalue *prev = NULL;
    ObjUpvalue *upvalue = vm->open_upvalues;
    while (upvalue && upvalue->location > local) {
        prev = upvalue;
        upvalue = upvalue->next;
    }
    if (upvalue && upvalue->location == local) {
        /* Found it, populate cache */
        if (slot_idx >= 0) {
            if (slot_idx >= vm->upvalue_cache_capacity) {
                int new_cap = slot_idx + 64;
                ObjUpvalue **new_cache = realloc(
                    vm->upvalue_cache, sizeof(ObjUpvalue *) * (size_t)new_cap);
                if (!new_cache) {
                    mg_fatal("Out of memory growing upvalue cache.");
                }
                vm->upvalue_cache = new_cache;
                memset(vm->upvalue_cache + vm->upvalue_cache_capacity, 0,
                       sizeof(ObjUpvalue *) * (new_cap - vm->upvalue_cache_capacity));
                vm->upvalue_cache_capacity = new_cap;
            }
            vm->upvalue_cache[slot_idx] = upvalue;
        }
        return upvalue;
    }

    ObjUpvalue *created = new_upvalue(vm, local);
    if (vm->current_coroutine) created->closed = OBJ_VAL(vm->current_coroutine);
    created->next = upvalue;
    if (prev) {
        prev->next = created;
    } else {
        vm->open_upvalues = created;
    }

    /* Cache the new upvalue */
    if (slot_idx >= 0) {
        if (slot_idx >= vm->upvalue_cache_capacity) {
            int new_cap = slot_idx + 64;
            ObjUpvalue **new_cache = realloc(
                vm->upvalue_cache, sizeof(ObjUpvalue *) * (size_t)new_cap);
            if (!new_cache) {
                mg_fatal("Out of memory growing upvalue cache.");
            }
            vm->upvalue_cache = new_cache;
            memset(vm->upvalue_cache + vm->upvalue_cache_capacity, 0,
                   sizeof(ObjUpvalue *) * (new_cap - vm->upvalue_cache_capacity));
            vm->upvalue_cache_capacity = new_cap;
        }
        vm->upvalue_cache[slot_idx] = created;
    }

    return created;
}

/* Close upvalues at or above a given stack slot */
static void close_upvalues(VM *vm, Value *last) {
    while (vm->open_upvalues && vm->open_upvalues->location >= last) {
        ObjUpvalue *upvalue = vm->open_upvalues;
        /* Invalidate cache entry */
        int slot_idx = (int)(upvalue->location - vm->stack);
        if (slot_idx >= 0 && slot_idx < vm->upvalue_cache_capacity) {
            vm->upvalue_cache[slot_idx] = NULL;
        }
        upvalue->closed = *upvalue->location;
        upvalue->location = &upvalue->closed;
        gc_write_barrier(vm, (Obj *)upvalue, upvalue->closed);
        vm->open_upvalues = upvalue->next;
    }
}

/* Reports vm.cancel, an expired deadline or the memory limit as a runtime
   error. The dispatch loop calls it once per INTERRUPT_CHECK_INTERVAL calls
   and back edges, where every live value is in a register, so it may
   collect. */
static MG_NOINLINE bool vm_interrupted(VM *vm) {
    if (MG_ATOMIC_LOAD_BOOL(vm->cancel_requested)) {
        /* Cancelling a script cancels its vm.spawn children. This runs on
           the VM's own thread, the only one that changes vm_tasks. */
        for (int i = 0; i < vm->vm_tasks.count; i++) {
            vm_task_request_cancel(vm->vm_tasks.items[i]);
        }
        vm_raise_error(vm, "CancelledError", "Execution cancelled.");
        return true;
    }
    if (vm->deadline_ms != 0 && monotonic_ms() >= vm->deadline_ms) {
        vm_raise_error(vm, "DeadlineError", "Execution deadline exceeded.");
        return true;
    }
    if (vm->memory_limit_reported) return true;
    if (vm->memory_limit_crossed) {
        gc_major_collect(vm);
        return gc_memory_limit_reached(vm, 0);
    }
    return false;
}

/* Calls the host's hook with where the script is. The hook is not called
   again while it runs, so its own vm_call work does not reach it. */
static bool run_hook(VM *vm) {
    CallFrame *frame = &vm->frames[vm->frame_count - 1];
    ObjFunction *fn = frame->closure->function;
    int line = 0;
    if (fn->chunk.count > 0 && fn->chunk.lines) {
        int offset = (int)(frame->ip - fn->chunk.code - 1);
        if (offset < 0) offset = 0;
        if (offset >= fn->chunk.count) offset = fn->chunk.count - 1;
        line = fn->chunk.lines[offset];
    }
    MgHookInfo info = {
        vm->ticks,
        fn->name ? string_chars(vm, fn->name) : "<fn>",
        fn->source_name ? string_chars(vm, fn->source_name) : "",
        line,
        vm->frame_count
    };
    vm->hook_running = true;
    static ObjNative hook_caller;  /* stands for the host's hook */
    ObjNative *outer = enter_native(vm, vm->calling_native ? vm->calling_native : &hook_caller);
    bool keep_going = vm->hook(vm, &info, vm->hook_userdata);
    vm->calling_native = outer;
    vm->hook_running = false;
    if (!keep_going && vm->last_error_message[0] == '\0') {
        vm_raise_error(vm, "HookError", "Stopped by the host's hook.");
    }
    return !keep_going || vm->last_error_message[0] != '\0';
}

/* The dispatch loop calls this when its countdown of calls and back edges
   runs out. It counts the ticks of the countdown that ended, runs the host's
   hook when its interval is up, checks for interrupts, and starts the next
   countdown: INTERRUPT_CHECK_INTERVAL ticks, or fewer to reach the hook on
   time. It may collect. */
static MG_NOINLINE bool vm_tick(VM *vm) {
    uint32_t period = vm->interrupt_period > 0 ? (uint32_t)vm->interrupt_period : 1;
    vm->ticks += period;
    if (vm->hook && !vm->hook_running) {
        if (vm->hook_remaining <= period) {
            vm->hook_remaining = vm->hook_interval;
            if (run_hook(vm)) return true;
        } else {
            vm->hook_remaining -= period;
        }
    }
    if (vm_interrupted(vm)) return true;
    uint32_t next = INTERRUPT_CHECK_INTERVAL;
    if (vm->hook && vm->hook_remaining < next) next = vm->hook_remaining;
    vm->interrupt_period = (int32_t)next;
    vm->interrupt_counter = (int32_t)next;
    return false;
}

void vm_set_hook(VM *vm, MgHook hook, uint32_t interval, void *userdata) {
    if (!vm) return;
    if (interval == 0) interval = 1;
    vm->hook = hook;
    vm->hook_userdata = hook ? userdata : NULL;
    vm->hook_interval = hook ? interval : 0;
    vm->hook_remaining = vm->hook_interval;
    /* Between runs the next countdown can start right away; a running
       script picks the new length up at its next check. */
    if (vm->frame_count == 0) {
        uint32_t next = INTERRUPT_CHECK_INTERVAL;
        if (hook && interval < next) next = interval;
        vm->ticks += (uint64_t)(vm->interrupt_period - vm->interrupt_counter);
        vm->interrupt_period = (int32_t)next;
        vm->interrupt_counter = (int32_t)next;
    }
}

uint64_t vm_ticks(VM *vm) {
    if (!vm) return 0;
    int32_t counted_in_period = vm->interrupt_period - vm->interrupt_counter;
    return vm->ticks + (counted_in_period > 0 ? (uint64_t)counted_in_period : 0);
}

void vm_raise_error(VM *vm, const char *kind, const char *message) {
    if (!vm) return;
    report_runtime_error(vm, kind, NULL, mg_format("%s", message ? message : "Runtime error."));
}

/* ========================================================================
 * VM Execution Loop (Computed Goto Dispatch)
 * ======================================================================== */
static InterpretResult run_dispatch_loop(VM *vm) {
    CallFrame *frame = &vm->frames[vm->frame_count - 1];
    Value * restrict slots = frame->slots;
    Instruction * restrict ip = frame->ip;
    const Value * restrict k = frame->closure->function->chunk.constants;
    int32_t interrupt_counter = vm->interrupt_counter;
    /* Operands for the shared name-based field paths (field_get_generic and
       field_set_generic) that the faster field handlers fall back to. */
    Value field_obj = NULL_VAL;
    Value field_value = NULL_VAL;
    ObjString *field_name = NULL;
    int field_dest = 0;
    /* The call that switch_coroutine handles. */
    ObjNative *switch_native = NULL;
    int switch_base = 0;
    int switch_arg_count = 0;
    int switch_expected = 0;

#if defined(__GNUC__) || defined(__clang__)
    /* One entry per opcode byte, so dispatch needs no bounds check: bytes
       past OP_COUNT reach LBL_INVALID_OPCODE. A dispatch this small is
       copied into each handler, so every handler has its own indirect
       jump for the branch predictor. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winitializer-overrides"
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Woverride-init"
#endif
    static void *const dispatch_table[256] = {
        [0 ... 255] = &&LBL_INVALID_OPCODE,
#define MG_OPCODE_LABEL(name) [OP_##name] = &&LBL_##name,
        MG_OPCODES(MG_OPCODE_LABEL)
#undef MG_OPCODE_LABEL
    };
#if defined(__clang__)
#pragma clang diagnostic pop
#else
#pragma GCC diagnostic pop
#endif
    #define DISPATCH()  goto *dispatch_table[GET_OPCODE(*ip)]
#else
    /* Switch dispatch for compilers without computed goto. It is an
       unsupported work in progress: slower, and not built by the Makefile,
       the bindings or CI. MSVC is not a supported compiler. */
    #define DISPATCH()  goto dispatch_switch
#endif

    #define READ_INST() (*ip++)
    #define R(i)        slots[i]
    #define K(i)        k[i]

    #define SAVE_FRAME()   do { frame->ip = ip; } while(0)
    #define LOAD_FRAME()   GO_ON_IN_FRAME(&vm->frames[vm->frame_count-1])
    #define GO_ON_IN_FRAME(running) do { frame = (running); \
                                slots = frame->slots; ip = frame->ip; \
                                k = frame->closure->function->chunk.constants; } while(0)
    /* GETFIELD_PROP and the *LOCAL_FIELD_PROP updates are followed by the
       TESTERRJMP that guards the `?` error path. On success they skip it and
       the error path themselves, so the pair costs one dispatch; on failure
       they store the error in its register and let it run. The error path
       has a fixed length (checked by the verifier), so the skip does not
       wait for the TESTERRJMP to load. */
    #define SKIP_ERROR_TEST() (ip += 1 + MG_FUSED_ERROR_PATH_WORDS)
    #define FAIL_TO_ERROR_TEST(error_value) (R(GET_AsBx_A(*ip)) = (error_value))

    /* Every value that is not a double is a NaN when it is read as one, and a
       calculation with a NaN gives a NaN. So a result that is a number shows
       that its operands were doubles, and a comparison that is ordered shows
       it too. Anything else is left to the code that follows. */
    #define STORE_IF_NUMBER(reg, calculation) do { \
        double calculated = (calculation); \
        if (__builtin_expect(calculated == calculated, 1)) { \
            R(reg) = NUMBER_VAL(calculated); \
            DISPATCH(); \
        } \
    } while(0)
    #define ORDERED_DOUBLES(a, b) \
        __builtin_expect(!__builtin_isunordered(AS_DOUBLE(a), AS_DOUBLE(b)), 1)

    /* Calls and loop back edges count down, and every
       INTERRUPT_CHECK_INTERVAL of them look for vm.cancel or an expired
       deadline, so the hot paths never read the clock. */
    #define CHECK_INTERRUPT() do { \
        if (__builtin_expect(--interrupt_counter <= 0, 0)) { \
            SAVE_FRAME(); \
            if (vm_tick(vm)) return INTERPRET_RUNTIME_ERROR; \
            interrupt_counter = vm->interrupt_counter; \
        } \
    } while(0)

#if defined(__GNUC__) || defined(__clang__)
    DISPATCH();
#else
    dispatch_switch:
    switch (GET_OPCODE(*ip)) {
#endif

/* A return leaves the callee's registers above the new stack top instead of
   clearing them: the next collection clears every slot above the top (see
   gc.c), so no slot that comes back into use can hold a freed object. The
   return from the bottom frame, which runs once, still clears its stack. */
#define RETURN_VALUES(first_reg, return_count) do {                                      \
    int _first = (first_reg);                                                            \
    int _ret_count = (return_count);                                                     \
    int _return_old_top = vm->stack_top;                                                 \
    int _return_caller_top = frame->caller_stack_top;                                    \
    if (vm->open_upvalues) {                                                             \
        close_upvalues(vm, slots);                                                       \
    }                                                                                    \
    vm->frame_count--;                                                                   \
    if (vm->frame_count == 0) {                                                          \
        if (vm->current_coroutine || vm->collect_returns) {                              \
            vm->yield_count = _ret_count > 256 ? 256 : _ret_count;                       \
            for (int _i = 0; _i < vm->yield_count; _i++) {                               \
                vm->yield_values[_i] = R(_first + _i);                                   \
            }                                                                            \
        }                                                                                \
        clear_stack_range(vm, _return_caller_top, _return_old_top);                      \
        vm->stack_top = _return_caller_top;                                              \
        vm->stack_size = _return_caller_top;                                             \
        goto bottom_frame_returned;                                                      \
    }                                                                                    \
    if (_ret_count == 1) {                                                               \
        Value _result = R(_first);                                                       \
        Value *_dest = slots;                                                            \
        int _expected = frame->expected_returns;                                         \
        frame = &vm->frames[vm->frame_count - 1];                                        \
        slots = frame->slots;                                                            \
        ip = frame->ip;                                                                  \
        k = frame->closure->function->chunk.constants;                                   \
        vm->stack_top = _return_caller_top;                                              \
        if (_expected > 0) {                                                             \
            _dest[0] = _result;                                                          \
            for (int _i = 1; _i < _expected; _i++) {                                     \
                _dest[_i] = NULL_VAL;                                                    \
            }                                                                            \
        }                                                                                \
        DISPATCH();                                                                      \
    }                                                                                    \
    Value _ret_vals[256];                                                                \
    for (int _i = 0; _i < _ret_count; _i++) {                                            \
        _ret_vals[_i] = R(_first + _i);                                                   \
    }                                                                                    \
    {                                                                                    \
        Value *_dest = slots;                                                            \
        int _expected = frame->expected_returns;                                         \
        LOAD_FRAME();                                                                    \
        vm->stack_top = _return_caller_top;                                              \
        int _write_count = (_ret_count < _expected) ? _ret_count : _expected;            \
        for (int _i = 0; _i < _write_count; _i++) {                                      \
            _dest[_i] = _ret_vals[_i];                                                   \
        }                                                                                \
        for (int _i = _write_count; _i < _expected; _i++) {                              \
            _dest[_i] = NULL_VAL;                                                        \
        }                                                                                \
    }                                                                                    \
    DISPATCH();                                                                          \
} while (0)

#define STORE_SINGLE_RESULT(base_reg, expected_count, result_value) do {                 \
    int _base = (base_reg);                                                              \
    int _expected = (expected_count);                                                     \
    if (_expected <= 0) {                                                                \
        break;                                                                           \
    }                                                                                    \
    R(_base) = (result_value);                                                           \
    if (_expected > 1 && IS_ERROR_OBJ(R(_base))) {                                           \
        R(_base + 1) = R(_base);                                                         \
        R(_base) = NULL_VAL;                                                             \
        for (int _i = 2; _i < _expected; _i++) {                                         \
            R(_base + _i) = NULL_VAL;                                                    \
        }                                                                                \
        break;                                                                           \
    }                                                                                    \
    for (int _i = 1; _i < _expected; _i++) {                                             \
        R(_base + _i) = NULL_VAL;                                                        \
    }                                                                                    \
} while (0)

/* A built-in that fails returns an Err, and the call then behaves like a
   script function returning null, err: a single binding gets null. Err()
   builds error values on purpose, so its result is kept. */
#define STORE_NATIVE_RESULT(native_obj, base_reg, expected_count, result_value) do {     \
    int _native_base = (base_reg);                                                       \
    int _native_expected = (expected_count);                                             \
    if (vm->native_return_count > 0) {                                                   \
        if (_native_expected <= 0) {                                                     \
            vm->native_return_count = 0;                                                 \
            break;                                                                       \
        }                                                                                \
        int _write_count = vm->native_return_count < _native_expected                    \
            ? vm->native_return_count : _native_expected;                                \
        for (int _i = 0; _i < _write_count; _i++) {                                      \
            R(_native_base + _i) = vm->native_return_values[_i];                         \
        }                                                                                \
        for (int _i = _write_count; _i < _native_expected; _i++) {                       \
            R(_native_base + _i) = NULL_VAL;                                             \
        }                                                                                \
        vm->native_return_count = 0;                                                     \
        break;                                                                           \
    }                                                                                    \
    Value _native_result = (result_value);                                               \
    if (_native_expected == 1 && IS_ERROR_OBJ(_native_result) &&                             \
        (native_obj)->function != native_Err) {                                          \
        _native_result = NULL_VAL;                                                       \
    }                                                                                    \
    STORE_SINGLE_RESULT(_native_base, _native_expected, _native_result);                 \
} while (0)

/* The loop does the work of coroutine.resume and yield itself when it can. */
#define SWITCH_IN_LOOP(native_obj, base_reg, arg_count_value, expected_count) do {       \
    if (__builtin_expect((native_obj)->switches, 0)) {                                   \
        switch_native = (native_obj);                                                    \
        switch_base = (base_reg);                                                        \
        switch_arg_count = (arg_count_value);                                            \
        switch_expected = (expected_count);                                              \
        goto switch_coroutine;                                                           \
    }                                                                                    \
} while (0)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LOADK:
#endif
LBL_LOADK: {
    Instruction inst = READ_INST();
    R(GET_A(inst)) = K(GET_Bx(inst));
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LOADBOOL:
#endif
LBL_LOADBOOL: {
    Instruction inst = READ_INST();
    R(GET_A(inst)) = BOOL_VAL(GET_B(inst) != 0);
    if (GET_C(inst)) ip++;
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LOADNIL:
#endif
LBL_LOADNIL: {
    Instruction inst = READ_INST();
    int a = GET_A(inst);
    R(a) = NULL_VAL;
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MOVE:
#endif
LBL_MOVE: {
    Instruction inst = READ_INST();
    R(GET_A(inst)) = R(GET_B(inst));
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GETGLOBAL:
#endif
LBL_GETGLOBAL: {
    Instruction inst = READ_INST();
    ObjString *name = AS_STRING(K(GET_Bx(inst)));
    TableEntry *entry = global_entry(vm, name);
    if (__builtin_expect(!entry, 0)) {
        SAVE_FRAME();
        undefined_global_error(vm, name);
        return INTERPRET_RUNTIME_ERROR;
    }
    R(GET_A(inst)) = entry->value;
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SETGLOBAL:
#endif
LBL_SETGLOBAL: {
    Instruction inst = READ_INST();
    ObjString *name = AS_STRING(K(GET_Bx(inst)));
    TableEntry *entry = global_entry(vm, name);
    if (__builtin_expect(entry != NULL, 1)) entry->value = R(GET_A(inst));
    else table_set(&vm->globals, name, R(GET_A(inst)));
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GETUPVAL:
#endif
LBL_GETUPVAL: {
    Instruction inst = READ_INST();
    R(GET_A(inst)) = *frame->closure->upvalues[GET_B(inst)]->location;
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SETUPVAL:
#endif
LBL_SETUPVAL: {
    Instruction inst = READ_INST();
    ObjUpvalue *upvalue = frame->closure->upvalues[GET_B(inst)];
    *upvalue->location = R(GET_A(inst));
    gc_write_barrier(vm, (Obj *)upvalue, *upvalue->location);
    DISPATCH();
}

/* Arithmetic */
/* ADD adds two numbers or joins two strings into a rope. */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADD:
#endif
LBL_ADD: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    Value vc = R(GET_C(inst));
    STORE_IF_NUMBER(GET_A(inst), AS_DOUBLE(vb) + AS_DOUBLE(vc));
    if (IS_INT(vb) && IS_INT(vc)) {
        R(GET_A(inst)) = int_or_number((long long)AS_INT(vb) + (long long)AS_INT(vc));
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc)) {
        R(GET_A(inst)) = NUMBER_VAL(AS_NUMBER(vb) + AS_NUMBER(vc));
    } else if (IS_OBJ(vb) && IS_OBJ(vc) &&
               AS_OBJ(vb)->type == OBJ_STRING && AS_OBJ(vc)->type == OBJ_STRING) {
        SAVE_FRAME();
        ObjString *joined = concat_strings(vm, (ObjString *)AS_OBJ(vb),
                                          (ObjString *)AS_OBJ(vc));
        if (!joined) return INTERPRET_RUNTIME_ERROR;
        R(GET_A(inst)) = OBJ_VAL(joined);
        LOAD_FRAME();
    } else {
        SAVE_FRAME();
        operand_type_error(vm, false, vb, vc);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

#define INT_BINARY_NUM_OP(op_name, operator)                               \
op_name: {                                                                 \
    Instruction inst = READ_INST();                                        \
    Value vb = R(GET_B(inst));                                             \
    Value vc = R(GET_C(inst));                                             \
    STORE_IF_NUMBER(GET_A(inst), AS_DOUBLE(vb) operator AS_DOUBLE(vc));    \
    if (IS_INT(vb) && IS_INT(vc)) {                   \
        R(GET_A(inst)) = int_or_number((long long)AS_INT(vb) operator (long long)AS_INT(vc)); \
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc)) {                         \
        R(GET_A(inst)) = NUMBER_VAL(AS_NUMBER(vb) operator AS_NUMBER(vc)); \
    } else {                                                               \
        SAVE_FRAME();                                                      \
        operand_type_error(vm, false, vb, vc);                             \
        return INTERPRET_RUNTIME_ERROR;                                     \
    }                                                                      \
    DISPATCH();                                                            \
}

#define BINARY_NUM_OP(op_name, operator)                                   \
op_name: {                                                                 \
    Instruction inst = READ_INST();                                        \
    Value vb = R(GET_B(inst));                                             \
    Value vc = R(GET_C(inst));                                             \
    STORE_IF_NUMBER(GET_A(inst), AS_DOUBLE(vb) operator AS_DOUBLE(vc));    \
    if (IS_NUMERIC(vb) && IS_NUMERIC(vc)) {                         \
        R(GET_A(inst)) = NUMBER_VAL(AS_NUMBER(vb) operator AS_NUMBER(vc)); \
    } else {                                                               \
        SAVE_FRAME();                                                      \
        operand_type_error(vm, false, vb, vc);                             \
        return INTERPRET_RUNTIME_ERROR;                                     \
    }                                                                      \
    DISPATCH();                                                            \
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUB:
#endif
INT_BINARY_NUM_OP(LBL_SUB, -)
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MUL:
#endif
LBL_MUL: {
    Instruction inst = READ_INST();
    Value left = R(GET_B(inst));
    Value right = R(GET_C(inst));
    Value product;
    STORE_IF_NUMBER(GET_A(inst), AS_DOUBLE(left) * AS_DOUBLE(right));
    if (!numeric_multiply_values(left, right, &product)) {
        SAVE_FRAME();
        operand_type_error(vm, false, left, right);
        return INTERPRET_RUNTIME_ERROR;
    }
    R(GET_A(inst)) = product;
    DISPATCH();
}
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_DIV:
#endif
BINARY_NUM_OP(LBL_DIV, /)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MOD:
#endif
LBL_MOD: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst)), vc = R(GET_C(inst));
    if (__builtin_expect(IS_NUMBER(vb) && IS_NUMBER(vc), 1)) {
        R(GET_A(inst)) = NUMBER_VAL(number_mod(AS_DOUBLE(vb), AS_DOUBLE(vc)));
    } else if (IS_INT(vb) && IS_INT(vc) && AS_INT(vc) != 0) {
        R(GET_A(inst)) = INT_VAL(int32_mod_nonzero(AS_INT(vb), AS_INT(vc)));
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc)) {
        R(GET_A(inst)) = NUMBER_VAL(number_mod(AS_NUMBER(vb), AS_NUMBER(vc)));
    } else {
        SAVE_FRAME();
        operand_type_error(vm, false, vb, vc);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_NEG:
#endif
LBL_NEG: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    if (IS_INT(vb)) {
        R(GET_A(inst)) = int_or_number(-(long long)AS_INT(vb));
    } else if (__builtin_expect(IS_NUMBER(vb), 1)) {
        R(GET_A(inst)) = NUMBER_VAL(-AS_DOUBLE(vb));
    } else if (IS_NUMERIC(vb)) {
        R(GET_A(inst)) = NUMBER_VAL(-AS_NUMBER(vb));
    } else {
        SAVE_FRAME();
        negate_type_error(vm, vb);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

/* Arithmetic with a constant, with an int fast path (ADDK, SUBK, MULK) */
#define FUSED_NUM_OP(op_name, operator)                                    \
op_name: {                                                                 \
    Instruction inst = READ_INST();                                        \
    Value vb = R(GET_B(inst));                                             \
    Value vc = K(GET_C(inst));                                             \
    STORE_IF_NUMBER(GET_A(inst), AS_DOUBLE(vb) operator AS_DOUBLE(vc));    \
    if (IS_INT(vb) && IS_INT(vc)) {                   \
        R(GET_A(inst)) = int_or_number((long long)AS_INT(vb) operator (long long)AS_INT(vc)); \
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc)) {                         \
        R(GET_A(inst)) = NUMBER_VAL(AS_NUMBER(vb) operator AS_NUMBER(vc)); \
    } else {                                                               \
        SAVE_FRAME();                                                      \
        operand_type_error(vm, false, vb, vc);                             \
        return INTERPRET_RUNTIME_ERROR;                                     \
    }                                                                      \
    DISPATCH();                                                            \
}

/* Arithmetic with a constant and no int fast path: DIVK, since division
   always gives a double */
#define FUSED_NUM_OP_DOUBLE(op_name, operator)                            \
op_name: {                                                                 \
    Instruction inst = READ_INST();                                        \
    Value vb = R(GET_B(inst));                                             \
    Value vc = K(GET_C(inst));                                             \
    STORE_IF_NUMBER(GET_A(inst), AS_DOUBLE(vb) operator AS_DOUBLE(vc));    \
    if (IS_NUMERIC(vb) && IS_NUMERIC(vc)) {                         \
        R(GET_A(inst)) = NUMBER_VAL(AS_NUMBER(vb) operator AS_NUMBER(vc)); \
    } else {                                                               \
        SAVE_FRAME();                                                      \
        operand_type_error(vm, false, vb, vc);                             \
        return INTERPRET_RUNTIME_ERROR;                                     \
    }                                                                      \
    DISPATCH();                                                            \
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADDK:
#endif
FUSED_NUM_OP(LBL_ADDK, +)
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUBK:
#endif
FUSED_NUM_OP(LBL_SUBK, -)
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MULK:
#endif
FUSED_NUM_OP(LBL_MULK, *)
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_DIVK:
#endif
FUSED_NUM_OP_DOUBLE(LBL_DIVK, /)
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MODK:
#endif
LBL_MODK: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    Value vc = K(GET_C(inst));
    if (IS_NUMBER(vb) && IS_NUMBER(vc)) {
        R(GET_A(inst)) = NUMBER_VAL(number_mod(AS_NUMBER(vb), AS_NUMBER(vc)));
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc)) {
        R(GET_A(inst)) = NUMBER_VAL(number_mod(AS_NUMBER(vb), AS_NUMBER(vc)));
    } else {
        SAVE_FRAME();
        operand_type_error(vm, false, vb, vc);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

/* Immediate arithmetic (register + signed 8-bit integer) */
#define INT_IMMEDIATE_NUM_OP(op_name, operator)                           \
op_name: {                                                                \
    Instruction inst = READ_INST();                                       \
    Value vb = R(GET_B(inst));                                            \
    int imm = GET_sC(inst);                                                \
    STORE_IF_NUMBER(GET_A(inst), AS_DOUBLE(vb) operator (double)imm);     \
    if (IS_INT(vb)) {                                \
        R(GET_A(inst)) = int_or_number((long long)AS_INT(vb) operator (long long)imm); \
    } else if (IS_NUMERIC(vb)) {                                          \
        R(GET_A(inst)) = NUMBER_VAL(AS_NUMBER(vb) operator (double)imm);  \
    } else {                                                              \
        SAVE_FRAME();                                                     \
        operand_type_error(vm, false, vb, INT_VAL(GET_sC(inst)));         \
        return INTERPRET_RUNTIME_ERROR;                                    \
    }                                                                     \
    DISPATCH();                                               \
}

#define IMMEDIATE_NUM_OP(op_name, operator)                               \
op_name: {                                                                \
    Instruction inst = READ_INST();                                       \
    Value vb = R(GET_B(inst));                                            \
    STORE_IF_NUMBER(GET_A(inst), AS_DOUBLE(vb) operator (double)GET_sC(inst)); \
    if (IS_NUMERIC(vb)) {                                          \
        R(GET_A(inst)) = NUMBER_VAL(AS_NUMBER(vb) operator (double)GET_sC(inst)); \
    } else {                                                              \
        SAVE_FRAME();                                                     \
        operand_type_error(vm, false, vb, INT_VAL(GET_sC(inst)));         \
        return INTERPRET_RUNTIME_ERROR;                                    \
    }                                                                     \
    DISPATCH();                                               \
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADDI:
#endif
INT_IMMEDIATE_NUM_OP(LBL_ADDI, +)
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUBI:
#endif
INT_IMMEDIATE_NUM_OP(LBL_SUBI, -)
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MULI:
#endif
LBL_MULI: {
    Instruction inst = READ_INST();
    int dest = (int)GET_A(inst);
    Value value = R(GET_B(inst));
    int immediate = GET_sC(inst);
    STORE_IF_NUMBER(dest, AS_DOUBLE(value) * (double)immediate);
    if (IS_INT(value)) {
        R(dest) = int_or_number((long long)AS_INT(value) *
                                (long long)immediate);
    } else if (IS_NUMERIC(value)) {
        R(dest) = NUMBER_VAL(AS_NUMBER(value) * (double)immediate);
    } else {
        SAVE_FRAME();
        operand_type_error(vm, false, value, INT_VAL(immediate));
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_DIVI:
#endif
IMMEDIATE_NUM_OP(LBL_DIVI, /)
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MODI:
#endif
LBL_MODI: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    int imm = GET_sC(inst);
    int32_t remainder;
    if (__builtin_expect(quick_remainder(vb, imm, &remainder), 1)) {
        R(GET_A(inst)) = NUMBER_VAL((double)remainder);
        DISPATCH();
    }
    if (IS_INT(vb) && imm != 0) {
        R(GET_A(inst)) = INT_VAL(int32_mod_immediate_nonzero(AS_INT(vb), imm));
    } else if (IS_NUMERIC(vb)) {
        R(GET_A(inst)) = NUMBER_VAL(number_mod_i(AS_NUMBER(vb), GET_sC(inst)));
    } else {
        SAVE_FRAME();
        operand_type_error(vm, false, vb, INT_VAL(imm));
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

/* Comparison. One used as a condition is compiled to a test and a jump
   instead (see the *_TEST instructions). */
#define STORE_COMPARISON_RESULT(inst, result) do {                         \
    R(GET_A(inst)) = BOOL_VAL(result);                                     \
    DISPATCH();                                                           \
} while (0)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_EQ:
#endif
LBL_EQ: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    Value vc = R(GET_C(inst));
    if (ORDERED_DOUBLES(vb, vc)) {
        STORE_COMPARISON_RESULT(inst, AS_DOUBLE(vb) == AS_DOUBLE(vc));
    }
    STORE_COMPARISON_RESULT(inst, registers_equal(vb, vc));
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_NEQ:
#endif
LBL_NEQ: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    Value vc = R(GET_C(inst));
    if (ORDERED_DOUBLES(vb, vc)) {
        STORE_COMPARISON_RESULT(inst, AS_DOUBLE(vb) != AS_DOUBLE(vc));
    }
    STORE_COMPARISON_RESULT(inst, !registers_equal(vb, vc));
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LT:
#endif
LBL_LT: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    Value vc = R(GET_C(inst));
    bool less;
    if (ORDERED_DOUBLES(vb, vc)) {
        less = AS_DOUBLE(vb) < AS_DOUBLE(vc);
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc)) {
        less = AS_NUMBER(vb) < AS_NUMBER(vc);
    } else {
        SAVE_FRAME();
        int holds = compare_operands(vm, vb, vc, false);
        if (holds < 0) return INTERPRET_RUNTIME_ERROR;
        less = holds;
    }
    STORE_COMPARISON_RESULT(inst, less);
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LE:
#endif
LBL_LE: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    Value vc = R(GET_C(inst));
    bool less_equal;
    if (ORDERED_DOUBLES(vb, vc)) {
        less_equal = AS_DOUBLE(vb) <= AS_DOUBLE(vc);
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc)) {
        less_equal = AS_NUMBER(vb) <= AS_NUMBER(vc);
    } else {
        SAVE_FRAME();
        int holds = compare_operands(vm, vb, vc, true);
        if (holds < 0) return INTERPRET_RUNTIME_ERROR;
        less_equal = holds;
    }
    STORE_COMPARISON_RESULT(inst, less_equal);
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_EQI:
#endif
LBL_EQI: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    int imm = GET_sC(inst);
    R(GET_A(inst)) = BOOL_VAL(vb == INT_VAL(imm) || AS_DOUBLE(vb) == (double)imm);
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_NEQI:
#endif
LBL_NEQI: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    int imm = GET_sC(inst);
    R(GET_A(inst)) = BOOL_VAL(vb != INT_VAL(imm) && AS_DOUBLE(vb) != (double)imm);
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LTI:
#endif
LBL_LTI: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    if (ORDERED_DOUBLES(vb, vb)) {
        R(GET_A(inst)) = BOOL_VAL(AS_DOUBLE(vb) < (double)GET_sC(inst));
    } else if (IS_INT(vb)) {
        R(GET_A(inst)) = BOOL_VAL(AS_INT(vb) < GET_sC(inst));
    } else if (IS_NUMBER(vb)) {
        R(GET_A(inst)) = FALSE_VAL;
    } else {
        SAVE_FRAME();
        operand_type_error(vm, true, vb, INT_VAL(GET_sC(inst)));
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LEI:
#endif
LBL_LEI: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    if (ORDERED_DOUBLES(vb, vb)) {
        R(GET_A(inst)) = BOOL_VAL(AS_DOUBLE(vb) <= (double)GET_sC(inst));
    } else if (IS_INT(vb)) {
        R(GET_A(inst)) = BOOL_VAL(AS_INT(vb) <= GET_sC(inst));
    } else if (IS_NUMBER(vb)) {
        R(GET_A(inst)) = FALSE_VAL;
    } else {
        SAVE_FRAME();
        operand_type_error(vm, true, vb, INT_VAL(GET_sC(inst)));
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GTI:
#endif
LBL_GTI: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    if (ORDERED_DOUBLES(vb, vb)) {
        R(GET_A(inst)) = BOOL_VAL(AS_DOUBLE(vb) > (double)GET_sC(inst));
    } else if (IS_INT(vb)) {
        R(GET_A(inst)) = BOOL_VAL(AS_INT(vb) > GET_sC(inst));
    } else if (IS_NUMBER(vb)) {
        R(GET_A(inst)) = FALSE_VAL;
    } else {
        SAVE_FRAME();
        operand_type_error(vm, true, vb, INT_VAL(GET_sC(inst)));
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GEI:
#endif
LBL_GEI: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    if (ORDERED_DOUBLES(vb, vb)) {
        R(GET_A(inst)) = BOOL_VAL(AS_DOUBLE(vb) >= (double)GET_sC(inst));
    } else if (IS_INT(vb)) {
        R(GET_A(inst)) = BOOL_VAL(AS_INT(vb) >= GET_sC(inst));
    } else if (IS_NUMBER(vb)) {
        R(GET_A(inst)) = FALSE_VAL;
    } else {
        SAVE_FRAME();
        operand_type_error(vm, true, vb, INT_VAL(GET_sC(inst)));
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

/* Each side goes on to its next instruction by a jump of its own, so the CPU
   predicts the two separately. */
#define INLINE_TEST_RESULT(result) do {                                    \
    if (result) {                                                          \
        ip++;                                                              \
        DISPATCH();                                                        \
    }                                                                     \
    ip += 1 + GET_sBx(*ip);                                                \
    DISPATCH();                                                           \
} while (0)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_EQI_TEST:
#endif
LBL_EQI_TEST: {
    Instruction inst = READ_INST();
    Value value = R(GET_A(inst));
    int imm = GET_sB(inst);
    INLINE_TEST_RESULT(value == INT_VAL(imm) || AS_DOUBLE(value) == (double)imm);
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_NEQI_TEST:
#endif
LBL_NEQI_TEST: {
    Instruction inst = READ_INST();
    Value value = R(GET_A(inst));
    int imm = GET_sB(inst);
    INLINE_TEST_RESULT(value != INT_VAL(imm) && AS_DOUBLE(value) != (double)imm);
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LTI_TEST:
#endif
LBL_LTI_TEST: {
    Instruction inst = READ_INST();
    Value value = R(GET_A(inst));
    if (ORDERED_DOUBLES(value, value)) {
        INLINE_TEST_RESULT(AS_DOUBLE(value) < (double)GET_sB(inst));
    }
    if (IS_INT(value)) {
        INLINE_TEST_RESULT(AS_INT(value) < GET_sB(inst));
    }
    if (IS_NUMBER(value)) INLINE_TEST_RESULT(false);
    SAVE_FRAME();
    operand_type_error(vm, true, value, INT_VAL(GET_sB(inst)));
    return INTERPRET_RUNTIME_ERROR;
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LEI_TEST:
#endif
LBL_LEI_TEST: {
    Instruction inst = READ_INST();
    Value value = R(GET_A(inst));
    if (ORDERED_DOUBLES(value, value)) {
        INLINE_TEST_RESULT(AS_DOUBLE(value) <= (double)GET_sB(inst));
    }
    if (IS_INT(value)) {
        INLINE_TEST_RESULT(AS_INT(value) <= GET_sB(inst));
    }
    if (IS_NUMBER(value)) INLINE_TEST_RESULT(false);
    SAVE_FRAME();
    operand_type_error(vm, true, value, INT_VAL(GET_sB(inst)));
    return INTERPRET_RUNTIME_ERROR;
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GTI_TEST:
#endif
LBL_GTI_TEST: {
    Instruction inst = READ_INST();
    Value value = R(GET_A(inst));
    if (ORDERED_DOUBLES(value, value)) {
        INLINE_TEST_RESULT(AS_DOUBLE(value) > (double)GET_sB(inst));
    }
    if (IS_INT(value)) {
        INLINE_TEST_RESULT(AS_INT(value) > GET_sB(inst));
    }
    if (IS_NUMBER(value)) INLINE_TEST_RESULT(false);
    SAVE_FRAME();
    operand_type_error(vm, true, value, INT_VAL(GET_sB(inst)));
    return INTERPRET_RUNTIME_ERROR;
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GEI_TEST:
#endif
LBL_GEI_TEST: {
    Instruction inst = READ_INST();
    Value value = R(GET_A(inst));
    if (ORDERED_DOUBLES(value, value)) {
        INLINE_TEST_RESULT(AS_DOUBLE(value) >= (double)GET_sB(inst));
    }
    if (IS_INT(value)) {
        INLINE_TEST_RESULT(AS_INT(value) >= GET_sB(inst));
    }
    if (IS_NUMBER(value)) INLINE_TEST_RESULT(false);
    SAVE_FRAME();
    operand_type_error(vm, true, value, INT_VAL(GET_sB(inst)));
    return INTERPRET_RUNTIME_ERROR;
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MODI_EQI_TEST:
#endif
LBL_MODI_EQI_TEST: {
    Instruction inst = READ_INST();
    Value value = R(GET_A(inst));
    int divisor = GET_sB(inst);
    int32_t remainder;
    if (__builtin_expect(quick_remainder(value, divisor, &remainder), 1)) {
        INLINE_TEST_RESULT(remainder == GET_sC(inst));
    }
    if (IS_INT(value) && divisor != 0) {
        INLINE_TEST_RESULT(
            int32_mod_immediate_nonzero(AS_INT(value), divisor) == GET_sC(inst));
    }
    if (IS_NUMERIC(value)) {
        double mod = number_mod_i(AS_NUMBER(value), divisor);
        INLINE_TEST_RESULT(mod == (double)GET_sC(inst));
    }
    SAVE_FRAME();
    operand_type_error(vm, false, value, INT_VAL(divisor));
    return INTERPRET_RUNTIME_ERROR;
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MODI_NEQI_TEST:
#endif
LBL_MODI_NEQI_TEST: {
    Instruction inst = READ_INST();
    Value value = R(GET_A(inst));
    int divisor = GET_sB(inst);
    int32_t remainder;
    if (__builtin_expect(quick_remainder(value, divisor, &remainder), 1)) {
        INLINE_TEST_RESULT(remainder != GET_sC(inst));
    }
    if (IS_INT(value) && divisor != 0) {
        INLINE_TEST_RESULT(
            int32_mod_immediate_nonzero(AS_INT(value), divisor) != GET_sC(inst));
    }
    if (IS_NUMERIC(value)) {
        double mod = number_mod_i(AS_NUMBER(value), divisor);
        INLINE_TEST_RESULT(mod != (double)GET_sC(inst));
    }
    SAVE_FRAME();
    operand_type_error(vm, false, value, INT_VAL(divisor));
    return INTERPRET_RUNTIME_ERROR;
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_EQ_TEST:
#endif
LBL_EQ_TEST: {
    Instruction inst = READ_INST();
    Value va = R(GET_A(inst));
    Value vb = R(GET_B(inst));
    if (ORDERED_DOUBLES(va, vb)) {
        INLINE_TEST_RESULT(AS_DOUBLE(va) == AS_DOUBLE(vb));
    }
    INLINE_TEST_RESULT(registers_equal(va, vb));
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_NEQ_TEST:
#endif
LBL_NEQ_TEST: {
    Instruction inst = READ_INST();
    Value va = R(GET_A(inst));
    Value vb = R(GET_B(inst));
    if (ORDERED_DOUBLES(va, vb)) {
        INLINE_TEST_RESULT(AS_DOUBLE(va) != AS_DOUBLE(vb));
    }
    INLINE_TEST_RESULT(!registers_equal(va, vb));
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LT_TEST:
#endif
LBL_LT_TEST: {
    Instruction inst = READ_INST();
    Value va = R(GET_A(inst));
    Value vb = R(GET_B(inst));
    if (ORDERED_DOUBLES(va, vb)) {
        INLINE_TEST_RESULT(AS_DOUBLE(va) < AS_DOUBLE(vb));
    }
    if (IS_NUMERIC(va) && IS_NUMERIC(vb)) {
        INLINE_TEST_RESULT(AS_NUMBER(va) < AS_NUMBER(vb));
    }
    SAVE_FRAME();
    int holds = compare_operands(vm, va, vb, false);
    if (holds < 0) return INTERPRET_RUNTIME_ERROR;
    INLINE_TEST_RESULT(holds);
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LE_TEST:
#endif
LBL_LE_TEST: {
    Instruction inst = READ_INST();
    Value va = R(GET_A(inst));
    Value vb = R(GET_B(inst));
    if (ORDERED_DOUBLES(va, vb)) {
        INLINE_TEST_RESULT(AS_DOUBLE(va) <= AS_DOUBLE(vb));
    }
    if (IS_NUMERIC(va) && IS_NUMERIC(vb)) {
        INLINE_TEST_RESULT(AS_NUMBER(va) <= AS_NUMBER(vb));
    }
    SAVE_FRAME();
    int holds = compare_operands(vm, va, vb, true);
    if (holds < 0) return INTERPRET_RUNTIME_ERROR;
    INLINE_TEST_RESULT(holds);
}

/* --- Logical --- */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_NOT:
#endif
LBL_NOT: {
    Instruction inst = READ_INST();
    R(GET_A(inst)) = BOOL_VAL(IS_FALSEY(R(GET_B(inst))));
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_TESTSET:
#endif
LBL_TESTSET: {
    Instruction inst = READ_INST();
    Value vb = R(GET_B(inst));
    bool truthy = !IS_FALSEY(vb);
    if (truthy == (GET_C(inst) != 0)) {
        R(GET_A(inst)) = vb;
        /* Inline the jump execution */
        Instruction jmp_inst = *ip++;
        ip += GET_sBx(jmp_inst);
    } else {
        ip++; /* skip the jump instruction */
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_TESTJMP:
#endif
LBL_TESTJMP: {
    Instruction inst = READ_INST();
    if (IS_FALSEY(R(GET_AsBx_A(inst)))) {
        ip += GET_AsBx_sBx(inst);
        DISPATCH();
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_TRUEJMP:
#endif
LBL_TRUEJMP: {
    Instruction inst = READ_INST();
    if (!IS_FALSEY(R(GET_AsBx_A(inst)))) {
        ip += GET_AsBx_sBx(inst);
        DISPATCH();
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_TESTERRJMP:
#endif
LBL_TESTERRJMP: {
    Instruction inst = READ_INST();
    if (!IS_ERROR_OBJ(R(GET_AsBx_A(inst)))) {
        ip += GET_AsBx_sBx(inst);
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_TOSTRING:
#endif
LBL_TOSTRING: {
    Instruction inst = READ_INST();
    Value val = R(GET_B(inst));
    if (IS_STRING(val)) {
        R(GET_A(inst)) = val;
        DISPATCH();
    }
    SAVE_FRAME();
    R(GET_A(inst)) = value_to_string(vm, val);
    if (vm->last_error_message[0] != '\0') return INTERPRET_RUNTIME_ERROR;
    LOAD_FRAME();
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LEN:
#endif
LBL_LEN: {
    Instruction inst = READ_INST();
    Value value = R(GET_B(inst));
    int types = GET_C(inst);
    if (IS_STRING(value) && (types & MG_LEN_STRING)) {
        R(GET_A(inst)) = NUMBER_VAL((double)AS_STRING(value)->length);
    } else if (IS_ARRAY(value) && (types & MG_LEN_ARRAY)) {
        R(GET_A(inst)) = NUMBER_VAL((double)AS_ARRAY(value)->count);
    } else if (IS_DICT(value) && (types & MG_LEN_DICT)) {
        R(GET_A(inst)) = NUMBER_VAL((double)AS_DICT(value)->count);
    } else {
        SAVE_FRAME();
        len_type_error(vm, types, value);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

/* --- Jumps --- */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_JMP:
#endif
LBL_JMP: {
    Instruction inst = READ_INST();
    int offset = GET_sBx(inst);
    if (__builtin_expect(offset < 0, 0)) {
        CHECK_INTERRUPT();
    }
    ip += offset;
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_LOOP:
#endif
LBL_LOOP: {
    CHECK_INTERRUPT();
    Instruction inst = READ_INST();
    int offset = GET_sBx(inst);
    ip -= offset;
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADDI_LOOP:
#endif
LBL_ADDI_LOOP: {
    CHECK_INTERRUPT();
    Instruction inst = READ_INST();
    int target = GET_A(inst);
    int imm = GET_sB(inst);
    int offset = GET_C(inst);
    Value vt = R(target);
    if (__builtin_expect(IS_INT(vt), 1)) {
        R(target) = int_or_number((long long)AS_INT(vt) + (long long)imm);
        ip -= offset;
        DISPATCH();
    }
    if (__builtin_expect(IS_NUMBER(vt), 1)) {
        R(target) = NUMBER_VAL(AS_DOUBLE(vt) + (double)imm);
        ip -= offset;
        DISPATCH();
    }
    SAVE_FRAME();
    operand_type_error(vm, false, vt, INT_VAL(imm));
    return INTERPRET_RUNTIME_ERROR;
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_FORPREP:
#endif
LBL_FORPREP: {
    CHECK_INTERRUPT();
    Instruction inst = READ_INST();
    int a = GET_A(inst);
    Value iter = R(a);
    Value limit = R(a + 1);
    if (__builtin_expect(IS_NUMERIC(iter) && IS_NUMERIC(limit), 1)) {
        if (__builtin_expect(!range_can_count(AS_NUMBER(iter), AS_NUMBER(limit)), 0)) {
            SAVE_FRAME();
            range_size_error(vm, AS_NUMBER(iter), AS_NUMBER(limit));
            return INTERPRET_RUNTIME_ERROR;
        }
        double before = AS_NUMBER(iter) - 1.0;
        if (__builtin_expect(before + 1.0 != AS_NUMBER(iter), 0)) {
            ip = range_fraction_start(&R(a), ip);
            DISPATCH();
        }
        R(a) = NUMBER_VAL(before);
        R(a + 1) = NUMBER_VAL(AS_NUMBER(limit));
    } else {
        SAVE_FRAME();
        range_bounds_error(vm, iter, limit);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_FORLOOP:
#endif
LBL_FORLOOP: {
    Instruction inst = READ_INST();
    int a = GET_AsBx_A(inst);
    double next = AS_DOUBLE(R(a)) + 1.0;
    if (__builtin_expect(next < AS_DOUBLE(R(a + 1)), 1)) {
        R(a) = NUMBER_VAL(next);
        CHECK_INTERRUPT();
        ip += GET_AsBx_sBx(inst);
        DISPATCH();
    }
    if (IS_NUMBER(R(a))) DISPATCH();
    SAVE_FRAME();
    int go = range_loop_advance(vm, &R(a), false);
    if (go < 0) return INTERPRET_RUNTIME_ERROR;
    if (go) goto range_loop_back;
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_FORLOOP_INC:
#endif
LBL_FORLOOP_INC: {
    Instruction inst = READ_INST();
    int a = GET_AsBx_A(inst);
    double next = AS_DOUBLE(R(a)) + 1.0;
    if (__builtin_expect(next <= AS_DOUBLE(R(a + 1)), 1)) {
        R(a) = NUMBER_VAL(next);
        CHECK_INTERRUPT();
        ip += GET_AsBx_sBx(inst);
        DISPATCH();
    }
    if (IS_NUMBER(R(a))) DISPATCH();
    SAVE_FRAME();
    int go = range_loop_advance(vm, &R(a), true);
    if (go < 0) return INTERPRET_RUNTIME_ERROR;
    if (go) goto range_loop_back;
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_JMP_FORLOOP:
#endif
LBL_JMP_FORLOOP: {
    /* It ends in the FORLOOP's own code, so that the two stay the same. */
    ip += 1 + GET_sBx(*ip);
    if (GET_OPCODE(*ip) == OP_FORLOOP) goto LBL_FORLOOP;
    goto LBL_FORLOOP_INC;
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_FORPREP_STEP:
#endif
LBL_FORPREP_STEP: {
    CHECK_INTERRUPT();
    Instruction inst = READ_INST();
    SAVE_FRAME();
    int go = range_step_prepare(vm, &R(GET_AsBx_A(inst)));
    if (go < 0) return INTERPRET_RUNTIME_ERROR;
    if (!go) ip += GET_AsBx_sBx(inst);
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_FORLOOP_STEP:
#endif
LBL_FORLOOP_STEP: {
    Instruction inst = READ_INST();
    int a = GET_AsBx_A(inst);
    Value iter_val = R(a);
    Value flag = R(a + 3);
    /* A whole-number range: the limit and step are ints. */
    if (__builtin_expect(IS_INT(iter_val) && IS_BOOL(flag), 1)) {
        int32_t step = AS_INT(R(a + 2));
        int32_t end = AS_INT(R(a + 1));
        int64_t next = (int64_t)AS_INT(iter_val) + step;
        if ((step > 0 ? next < end : next > end) || (next == end && AS_BOOL(flag))) {
            R(a) = INT_VAL((int32_t)next);
            goto range_loop_back;
        }
        DISPATCH();
    }
    SAVE_FRAME();
    int go = range_step_advance(vm, &R(a));
    if (go < 0) return INTERPRET_RUNTIME_ERROR;
    if (go) goto range_loop_back;
    DISPATCH();
}

/* A FORLOOP that keeps going: back to the start of the loop's body. */
range_loop_back: {
    CHECK_INTERRUPT();
    ip += GET_AsBx_sBx(ip[-1]);
    DISPATCH();
}
/* Closures */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_CLOSURE:
#endif
LBL_CLOSURE: {
    Instruction inst = READ_INST();
    ObjFunction *fn = AS_FUNCTION(K(GET_Bx(inst)));
    ObjClosure *closure = new_closure(vm, fn);
    R(GET_A(inst)) = OBJ_VAL(closure);

    for (int i = 0; i < closure->upvalue_count; i++) {
        Instruction upval_inst = READ_INST();
        int is_local = GET_OPCODE(upval_inst);
        int index = GET_A(upval_inst);
        if (is_local) {
            closure->upvalues[i] = capture_upvalue(vm, &slots[index]);
        } else {
            closure->upvalues[i] = frame->closure->upvalues[index];
        }
        gc_write_barrier(vm, (Obj *)closure, OBJ_VAL(closure->upvalues[i]));
    }
    DISPATCH();
}

#define CALL_CLOSURE_FAST(closure_value, base_value, arg_count_value, expected_value) do { \
    ObjClosure *call_closure__ = (closure_value);                               \
    ObjFunction *call_fn__ = call_closure__->function;                          \
    int call_base__ = (base_value);                                             \
    int call_arg_count__ = (arg_count_value);                                   \
    int call_expected__ = (expected_value);                                     \
    CHECK_INTERRUPT();                                                          \
    if (__builtin_expect(call_fn__->arity != call_arg_count__, 0)) {            \
        SAVE_FRAME();                                                           \
        call_arity_error(vm, call_fn__, call_arg_count__);                      \
        return INTERPRET_RUNTIME_ERROR;                                         \
    }                                                                           \
    if (__builtin_expect(vm->frame_count >= vm->frame_capacity, 0)) {           \
        SAVE_FRAME();                                                           \
        if (!grow_frames(vm)) return INTERPRET_RUNTIME_ERROR;                   \
        frame = &vm->frames[vm->frame_count - 1];                               \
    }                                                                           \
    int call_needed__ = (int)(slots - vm->stack) + call_base__ + call_fn__->reg_count; \
    if (__builtin_expect(vm->stack_capacity < call_needed__, 0)) {              \
        SAVE_FRAME();                                                           \
        ensure_stack(vm, call_needed__);                                        \
        slots = frame->slots;                                                   \
    }                                                                           \
    frame->ip = ip;                                                             \
    CallFrame *call_new_frame__ = frame + 1;                                    \
    vm->frame_count++;                                                          \
    call_new_frame__->closure = call_closure__;                                 \
    call_new_frame__->expected_returns = call_expected__;                       \
    call_new_frame__->caller_stack_top = vm->stack_top;                         \
    frame = call_new_frame__;                                                  \
    slots = slots + call_base__;                                                \
    ip = call_fn__->chunk.code;                                                 \
    k = call_fn__->chunk.constants;                                             \
    frame->ip = ip;                                                             \
    frame->slots = slots;                                                       \
    if (call_needed__ > vm->stack_top) vm->stack_top = call_needed__;           \
    if (call_needed__ > vm->stack_size) vm->stack_size = call_needed__;         \
    DISPATCH();                                                                 \
} while (0)

#define CALL_NON_CLOSURE_SLOW(callee_value, base_value, arg_count_value) do {   \
    Value slow_callee__ = (callee_value);                                       \
    int slow_base__ = (base_value);                                             \
    int slow_arg_count__ = (arg_count_value);                                   \
    SAVE_FRAME();                                                               \
    if (IS_NATIVE(slow_callee__)) {                                             \
        ObjNative *native__ = AS_NATIVE(slow_callee__);                         \
        if (native__->arity >= 0 && native__->arity != slow_arg_count__) {       \
            native_arity_error(vm, native__, slow_arg_count__);                  \
            return INTERPRET_RUNTIME_ERROR;                                     \
        }                                                                       \
        vm->native_return_count = 0;                                             \
        Value result__ = invoke_native(vm, native__, slow_arg_count__, &slots[slow_base__ + 1]); \
        if (vm->last_error_message[0] != '\0') return INTERPRET_RUNTIME_ERROR;   \
        frame = &vm->frames[vm->frame_count - 1];                               \
        slots = frame->slots;                                                   \
        ip = frame->ip;                                                         \
        k = frame->closure->function->chunk.constants;                          \
        STORE_NATIVE_RESULT(native__, slow_base__, 1, result__);                \
        if (vm->yield_requested) goto coroutine_yielded;                         \
        DISPATCH();                                                             \
    }                                                                           \
    if (IS_FFI(slow_callee__)) {                                                \
        ObjFFI *ffi__ = AS_FFI(slow_callee__);                                  \
        if (ffi__->arity != slow_arg_count__) {                                 \
            ffi_arity_error(vm, ffi__, slow_arg_count__);                       \
            return INTERPRET_RUNTIME_ERROR;                                     \
        }                                                                       \
        double (*fn1__)(double) = (double (*)(double))ffi__->c_function;         \
        double (*fn2__)(double, double) = (double (*)(double, double))ffi__->c_function; \
        Value result__ = NULL_VAL;                                              \
        if (ffi__->arity == 1) {                                                 \
            double v1__;                                                        \
            if (!ffi_read_number_arg(vm, ffi__, 0, slots[slow_base__ + 1], &v1__)) return INTERPRET_RUNTIME_ERROR; \
            result__ = NUMBER_VAL(fn1__(v1__));                                 \
        } else if (ffi__->arity == 2) {                                          \
            double v1__;                                                        \
            double v2__;                                                        \
            if (!ffi_read_number_arg(vm, ffi__, 0, slots[slow_base__ + 1], &v1__)) return INTERPRET_RUNTIME_ERROR; \
            if (!ffi_read_number_arg(vm, ffi__, 1, slots[slow_base__ + 2], &v2__)) return INTERPRET_RUNTIME_ERROR; \
            result__ = NUMBER_VAL(fn2__(v1__, v2__));                           \
        } else {                                                                \
            vm_runtime_error(vm, "The C function %s takes %d parameters, but 1 or 2 are supported.", ffi__->name->chars, ffi__->arity); \
            return INTERPRET_RUNTIME_ERROR;                                     \
        }                                                                       \
        frame = &vm->frames[vm->frame_count - 1];                               \
        slots = frame->slots;                                                   \
        ip = frame->ip;                                                         \
        k = frame->closure->function->chunk.constants;                          \
        STORE_SINGLE_RESULT(slow_base__, 1, result__);                          \
        DISPATCH();                                                             \
    }                                                                           \
    if (IS_STRUCT(slow_callee__)) {                                             \
        ObjStruct *klass__ = AS_STRUCT_OBJ(slow_callee__);                      \
        if (__builtin_expect(slow_arg_count__ > klass__->field_count, 0)) {     \
            struct_arity_error(vm, klass__, slow_arg_count__);                  \
            return INTERPRET_RUNTIME_ERROR;                                     \
        }                                                                       \
        ObjInstance *inst_obj__ = new_instance(vm, klass__);                    \
        for (int i__ = 0; i__ < slow_arg_count__; i__++) {                      \
            inst_obj__->fields[i__] = slots[slow_base__ + 1 + i__];             \
        }                                                                       \
        STORE_SINGLE_RESULT(slow_base__, 1, OBJ_VAL(inst_obj__));               \
        LOAD_FRAME();                                                           \
        DISPATCH();                                                             \
    }                                                                           \
    call_type_error(vm, slow_callee__);                                         \
    return INTERPRET_RUNTIME_ERROR;                                             \
} while (0)

/* Function Calls */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_CALLG:
#endif
LBL_CALLG: {
    Instruction inst = READ_INST();
    int base = GET_A(inst);
    int arg_count = GET_B(inst);
    int expected = 1;
    ObjString *name = AS_STRING(K(GET_C(inst)));

    TableEntry *entry = global_entry(vm, name);
    if (__builtin_expect(!entry, 0)) {
        SAVE_FRAME();
        undefined_global_error(vm, name);
        return INTERPRET_RUNTIME_ERROR;
    }
    Value callee = entry->value;
    R(base) = callee;

    if (__builtin_expect(IS_CLOSURE(callee), 1)) {
        CALL_CLOSURE_FAST(AS_CLOSURE(callee), base, arg_count, expected);
    }

    SAVE_FRAME();

    if (IS_NATIVE(callee)) {
        ObjNative *native = AS_NATIVE(callee);
        if (native->arity >= 0 && native->arity != arg_count) {
            native_arity_error(vm, native, arg_count);
            return INTERPRET_RUNTIME_ERROR;
        }
        SWITCH_IN_LOOP(native, base, arg_count, expected);
        vm->native_return_count = 0;
        Value result = invoke_native(vm, native, arg_count, &slots[base + 1]);
        if (vm->last_error_message[0] != '\0') return INTERPRET_RUNTIME_ERROR;
        frame = &vm->frames[vm->frame_count - 1];
        slots = frame->slots;
        ip = frame->ip;
        k = frame->closure->function->chunk.constants;
        STORE_NATIVE_RESULT(native, base, expected, result);
        if (vm->yield_requested) goto coroutine_yielded;
        DISPATCH();
    }

    if (IS_FFI(callee)) {
        ObjFFI *ffi = AS_FFI(callee);
        if (ffi->arity != arg_count) {
            ffi_arity_error(vm, ffi, arg_count);
            return INTERPRET_RUNTIME_ERROR;
        }
        double (*fn1)(double) = (double (*)(double))ffi->c_function;
        double (*fn2)(double, double) = (double (*)(double, double))ffi->c_function;
        Value result = NULL_VAL;
        if (ffi->arity == 1) {
            double v1;
            if (!ffi_read_number_arg(vm, ffi, 0, slots[base + 1], &v1)) return INTERPRET_RUNTIME_ERROR;
            result = NUMBER_VAL(fn1(v1));
        } else if (ffi->arity == 2) {
            double v1;
            double v2;
            if (!ffi_read_number_arg(vm, ffi, 0, slots[base + 1], &v1)) return INTERPRET_RUNTIME_ERROR;
            if (!ffi_read_number_arg(vm, ffi, 1, slots[base + 2], &v2)) return INTERPRET_RUNTIME_ERROR;
            result = NUMBER_VAL(fn2(v1, v2));
        } else {
            vm_runtime_error(vm, "The C function %s takes %d parameters, but 1 or 2 are supported.", ffi->name->chars, ffi->arity);
            return INTERPRET_RUNTIME_ERROR;
        }
        frame = &vm->frames[vm->frame_count - 1];
        slots = frame->slots;
        ip = frame->ip;
        k = frame->closure->function->chunk.constants;
        STORE_SINGLE_RESULT(base, expected, result);
        if (vm->yield_requested) goto coroutine_yielded;
        DISPATCH();
    }

    if (IS_STRUCT(callee)) {
        ObjStruct *klass = AS_STRUCT_OBJ(callee);
        if (__builtin_expect(arg_count > klass->field_count, 0)) {
            struct_arity_error(vm, klass, arg_count);
            return INTERPRET_RUNTIME_ERROR;
        }
        ObjInstance *inst_obj = new_instance(vm, klass);
        for (int i = 0; i < arg_count; i++) {
            inst_obj->fields[i] = slots[base + 1 + i];
        }
        STORE_SINGLE_RESULT(base, expected, OBJ_VAL(inst_obj));
        LOAD_FRAME();
        DISPATCH();
    }

    global_call_type_error(vm, name, callee);
    return INTERPRET_RUNTIME_ERROR;
}

#define MCALL_DISPATCH_BODY(base, arg_count, expected) do {                       \
    Value callee = R(base);                                                        \
    if (__builtin_expect(IS_CLOSURE(callee), 1)) {                                 \
        CALL_CLOSURE_FAST(AS_CLOSURE(callee), base, arg_count, expected);          \
    }                                                                              \
    SAVE_FRAME();                                                                  \
    if (IS_NATIVE(callee)) {                                                       \
        ObjNative *native = AS_NATIVE(callee);                                     \
        if (native->arity >= 0 && native->arity != arg_count) {                    \
            native_arity_error(vm, native, arg_count);                             \
            return INTERPRET_RUNTIME_ERROR;                                        \
        }                                                                          \
        SWITCH_IN_LOOP(native, base, arg_count, expected);                         \
        vm->native_return_count = 0;                                               \
        Value result = invoke_native(vm, native, arg_count, &slots[base + 1]);     \
        if (vm->last_error_message[0] != '\0') return INTERPRET_RUNTIME_ERROR;     \
        frame = &vm->frames[vm->frame_count - 1];                                  \
        slots = frame->slots;                                                      \
        ip = frame->ip;                                                            \
        k = frame->closure->function->chunk.constants;                             \
        STORE_NATIVE_RESULT(native, base, expected, result);                       \
        if (vm->yield_requested) goto coroutine_yielded;                           \
        DISPATCH();                                                                \
    }                                                                              \
    if (IS_FFI(callee)) {                                                          \
        ObjFFI *ffi = AS_FFI(callee);                                              \
        if (ffi->arity != arg_count) {                                             \
            ffi_arity_error(vm, ffi, arg_count);                                   \
            return INTERPRET_RUNTIME_ERROR;                                        \
        }                                                                          \
        double (*fn1)(double) = (double (*)(double))ffi->c_function;               \
        double (*fn2)(double, double) = (double (*)(double, double))ffi->c_function; \
        Value result = NULL_VAL;                                                   \
        if (ffi->arity == 1) {                                                     \
            double v1;                                                             \
            if (!ffi_read_number_arg(vm, ffi, 0, slots[base + 1], &v1))            \
                return INTERPRET_RUNTIME_ERROR;                                    \
            result = NUMBER_VAL(fn1(v1));                                          \
        } else if (ffi->arity == 2) {                                              \
            double v1, v2;                                                         \
            if (!ffi_read_number_arg(vm, ffi, 0, slots[base + 1], &v1) ||          \
                !ffi_read_number_arg(vm, ffi, 1, slots[base + 2], &v2))            \
                return INTERPRET_RUNTIME_ERROR;                                    \
            result = NUMBER_VAL(fn2(v1, v2));                                      \
        } else {                                                                   \
            vm_runtime_error(vm, "The C function %s takes %d parameters, but 1 or 2 are supported.", ffi->name->chars, ffi->arity); \
            return INTERPRET_RUNTIME_ERROR;                                        \
        }                                                                          \
        frame = &vm->frames[vm->frame_count - 1];                                  \
        slots = frame->slots;                                                      \
        ip = frame->ip;                                                            \
        k = frame->closure->function->chunk.constants;                             \
        STORE_SINGLE_RESULT(base, expected, result);                               \
        DISPATCH();                                                                \
    }                                                                              \
    if (IS_STRUCT(callee)) {                                                       \
        ObjStruct *klass = AS_STRUCT_OBJ(callee);                                  \
        if (__builtin_expect(arg_count > klass->field_count, 0)) {                 \
            struct_arity_error(vm, klass, arg_count);                              \
            return INTERPRET_RUNTIME_ERROR;                                        \
        }                                                                          \
        ObjInstance *inst_obj = new_instance(vm, klass);                           \
        for (int i = 0; i < arg_count; i++) {                                      \
            inst_obj->fields[i] = slots[base + 1 + i];                             \
        }                                                                          \
        STORE_SINGLE_RESULT(base, expected, OBJ_VAL(inst_obj));                    \
        LOAD_FRAME();                                                              \
        DISPATCH();                                                                \
    }                                                                              \
    call_type_error(vm, callee);                                                   \
    return INTERPRET_RUNTIME_ERROR;                                                \
} while(0)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MCALL:
#endif
LBL_MCALL: {
    Instruction inst = READ_INST();
    int base = GET_A(inst);
    int arg_count = GET_B(inst);
    int expected = GET_C(inst) - 1;

    Value self = R(base + 1);
    if (!IS_INSTANCE(self) && !IS_NATIVE_HANDLE(self)) {
        arg_count--;
        for(int i = 0; i < arg_count; i++) {
            R(base + 1 + i) = R(base + 2 + i);
        }
    }

    MCALL_DISPATCH_BODY(base, arg_count, expected);
}

#define MCALLFIELD_RUN(expected_value) do {                                           \
    Instruction inst = READ_INST();                                                   \
    int base = GET_A(inst);                                                           \
    int arg_count = GET_B(inst);                                                       \
    int expected = (expected_value);                                                   \
    ObjString *name = AS_STRING(K(GET_C(inst)));                                      \
    Value self = R(base + 1);                                                          \
    Value callee = NULL_VAL;                                                           \
    if (IS_INSTANCE(self)) {                                                           \
        ObjInstance *inst_obj = AS_INSTANCE(self);                                     \
        ObjStruct *klass = inst_obj->klass;                                            \
        uint32_t method_slot = (((uint32_t)(uintptr_t)klass >> 3) ^                    \
                                ((uint32_t)(uintptr_t)name >> 5)) &                    \
                               (METHOD_IC_SIZE - 1);                                  \
        MethodICEntry *method_ic = &vm->method_ic[method_slot];                       \
        if (__builtin_expect(method_ic->klass == klass && method_ic->name == name, 1)) { \
            callee = method_ic->method;                                                \
        } else if (dict_get(klass->methods, name, &callee)) {                          \
            method_ic->klass = klass;                                                  \
            method_ic->name = name;                                                    \
            method_ic->method = callee;                                                \
        }                                                                              \
    } else if (IS_DICT(self)) {                                                        \
        dict_get_field(AS_DICT(self), name, &callee);                            \
    } else if (IS_NATIVE_HANDLE(self)) {                                                \
        dict_get(AS_NATIVE_HANDLE(self)->methods, name, &callee);                      \
    }                                                                                  \
    if (IS_NULL(callee)) {                                                             \
        SAVE_FRAME();                                                                  \
        method_missing_error(vm, self, name);                                          \
        return INTERPRET_RUNTIME_ERROR;                                                \
    }                                                                                  \
    if (!IS_INSTANCE(self) && !IS_NATIVE_HANDLE(self)) {                               \
        arg_count--;                                                                   \
        for (int i = 0; i < arg_count; i++) {                                          \
            R(base + 1 + i) = R(base + 2 + i);                                         \
        }                                                                              \
    }                                                                                  \
    R(base) = callee;                                                                  \
    MCALL_DISPATCH_BODY(base, arg_count, expected);                                    \
} while (0)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MCALLFIELD:
#endif
LBL_MCALLFIELD: {
    MCALLFIELD_RUN(1);
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MCALLFIELD0:
#endif
LBL_MCALLFIELD0: {
    MCALLFIELD_RUN(0);
}

#undef MCALLFIELD_RUN
#undef MCALL_DISPATCH_BODY

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_CALLR:
#endif
LBL_CALLR: {
    Instruction inst = READ_INST();
    int base = GET_A(inst);
    int arg_count = GET_C(inst);
    Value callee = R(GET_B(inst));
    R(base) = callee;

    if (__builtin_expect(IS_CLOSURE(callee), 1)) {
        CALL_CLOSURE_FAST(AS_CLOSURE(callee), base, arg_count, 1);
    }

    CALL_NON_CLOSURE_SLOW(callee, base, arg_count);
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_CALLSELF:
#endif
LBL_CALLSELF: {
    Instruction inst = READ_INST();
    int base = GET_A(inst);
    int arg_count = GET_B(inst);
    int expected = GET_C(inst) - 1;
    ObjClosure *closure = frame->closure;
    R(base) = OBJ_VAL(closure);
    CALL_CLOSURE_FAST(closure, base, arg_count, expected);
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADDUP:
#endif
LBL_ADDUP: {
    Instruction inst = READ_INST();
    ObjUpvalue *upvalue = frame->closure->upvalues[GET_A(inst)];
    Value *loc = upvalue->location;
    Value vb = *loc;
    Value vc = R(GET_B(inst));
    double sum = AS_DOUBLE(vb) + AS_DOUBLE(vc);
    if (__builtin_expect(sum == sum, 1)) {
        *loc = NUMBER_VAL(sum);
        DISPATCH();   /* a number needs no write barrier */
    } else if (IS_INT(vb) && IS_INT(vc)) {
        *loc = int_or_number((long long)AS_INT(vb) + (long long)AS_INT(vc));
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc)) {
        *loc = NUMBER_VAL(AS_NUMBER(vb) + AS_NUMBER(vc));
    } else if (IS_OBJ(vb) && IS_OBJ(vc) &&
               AS_OBJ(vb)->type == OBJ_STRING && AS_OBJ(vc)->type == OBJ_STRING) {
        SAVE_FRAME();
        ObjString *joined = concat_strings(vm, (ObjString *)AS_OBJ(vb),
                                          (ObjString *)AS_OBJ(vc));
        if (!joined) return INTERPRET_RUNTIME_ERROR;
        *loc = OBJ_VAL(joined);
        LOAD_FRAME();
    } else {
        SAVE_FRAME();
        operand_type_error(vm, false, vb, vc);
        return INTERPRET_RUNTIME_ERROR;
    }
    gc_write_barrier(vm, (Obj *)upvalue, *loc);
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADDLOCAL:
#endif
LBL_ADDLOCAL: {
    Instruction inst = READ_INST();
    int target = GET_A(inst);
    Value vb = R(target);
    Value vc = R(GET_B(inst));
    STORE_IF_NUMBER(target, AS_DOUBLE(vb) + AS_DOUBLE(vc));
    if (IS_INT(vb) && IS_INT(vc)) {
        R(target) = int_or_number((long long)AS_INT(vb) + (long long)AS_INT(vc));
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc)) {
        R(target) = NUMBER_VAL(AS_NUMBER(vb) + AS_NUMBER(vc));
    } else if (IS_OBJ(vb) && IS_OBJ(vc) &&
               AS_OBJ(vb)->type == OBJ_STRING && AS_OBJ(vc)->type == OBJ_STRING) {
        SAVE_FRAME();
        ObjString *joined = concat_strings(vm, AS_STRING(vb), AS_STRING(vc));
        if (!joined) return INTERPRET_RUNTIME_ERROR;
        R(target) = OBJ_VAL(joined);
        LOAD_FRAME();
    } else {
        SAVE_FRAME();
        operand_type_error(vm, false, vb, vc);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUBLOCAL:
#endif
LBL_SUBLOCAL: {
    Instruction inst = READ_INST();
    int target = GET_A(inst);
    Value vb = R(target);
    Value vc = R(GET_B(inst));
    STORE_IF_NUMBER(target, AS_DOUBLE(vb) - AS_DOUBLE(vc));
    if (IS_INT(vb) && IS_INT(vc)) {
        R(target) = int_or_number((long long)AS_INT(vb) - (long long)AS_INT(vc));
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc)) {
        R(target) = NUMBER_VAL(AS_NUMBER(vb) - AS_NUMBER(vc));
    } else {
        SAVE_FRAME();
        operand_type_error(vm, false, vb, vc);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

#define LOCAL_FIELD_PROP_UPDATE(label, opcode, operator, subtract, allow_concat) do {    \
label: {                                                                                 \
    Instruction inst = READ_INST();                                                      \
    int target = GET_A(inst);                                                            \
    Value obj = R(GET_B(inst));                                                          \
    ObjString *name = AS_STRING(K(GET_C(inst)));                                         \
    Value lhs = R(target);                                                               \
    Value rhs = NULL_VAL;                                                                \
    if (__builtin_expect(IS_DICT(obj), 1)) {                                             \
        ObjDict *dict = AS_DICT(obj);                                                    \
        const Value *recent = dict_recent_value(dict, name);                             \
        if (__builtin_expect(recent != NULL, 1)) {                                       \
            rhs = *recent;                                                               \
            double updated = AS_DOUBLE(lhs) operator AS_DOUBLE(rhs);                     \
            if (__builtin_expect(updated == updated, 1)) {                               \
                R(target) = NUMBER_VAL(updated);                                         \
                SKIP_ERROR_TEST();                                                       \
                DISPATCH();                             \
            }                                                                            \
        }                                                                                \
    } else if (IS_INSTANCE(obj)) {                                                       \
        ObjInstance *instance = AS_INSTANCE(obj);                                        \
        ObjStruct *klass = instance->klass;                                              \
        uint32_t cache_slot =                                                           \
            (((uint32_t)(uintptr_t)klass) ^                                             \
             ((uint32_t)(uintptr_t)name >> 4)) &                                        \
            (FIELD_IC_SIZE - 1);                                                        \
        FieldICEntry *ic = &vm->field_ic[cache_slot];                                   \
        if (__builtin_expect(ic->klass == klass && ic->name == name, 1)) {              \
            rhs = instance->fields[ic->index];                                          \
            double updated = AS_DOUBLE(lhs) operator AS_DOUBLE(rhs);                     \
            if (__builtin_expect(updated == updated, 1)) {                               \
                R(target) = NUMBER_VAL(updated);                                         \
                SKIP_ERROR_TEST();                                                       \
                DISPATCH();                             \
            }                                                                            \
        }                                                                                \
    }                                                                                    \
    SAVE_FRAME();                                                                        \
    Value result = NULL_VAL;                                                            \
    Value error = NULL_VAL;                                                             \
    LocalFieldUpdateResult update_result = local_field_prop_update_slow(                \
        vm, obj, name, lhs, (subtract), (allow_concat), &result, &error);                \
    if (update_result == LOCAL_FIELD_UPDATE_RUNTIME_ERROR) {                            \
        return INTERPRET_RUNTIME_ERROR;                                                  \
    }                                                                                    \
    LOAD_FRAME();                                                                        \
    if (update_result == LOCAL_FIELD_UPDATE_OK) {                                       \
        R(target) = result;                                                              \
        SKIP_ERROR_TEST();                                                               \
        DISPATCH();                                     \
    }                                                                                    \
    FAIL_TO_ERROR_TEST(error);                                                           \
    DISPATCH();                                                                          \
}                                                                                       \
} while (0)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADDLOCAL_FIELD_PROP:
#endif
LOCAL_FIELD_PROP_UPDATE(LBL_ADDLOCAL_FIELD_PROP, OP_ADDLOCAL_FIELD_PROP,
                        +, false, true);

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUBLOCAL_FIELD_PROP:
#endif
LOCAL_FIELD_PROP_UPDATE(LBL_SUBLOCAL_FIELD_PROP, OP_SUBLOCAL_FIELD_PROP,
                        -, true, false);

#undef LOCAL_FIELD_PROP_UPDATE

#define LOCAL_LEN_UPDATE(label, operator)                                      \
label: {                                                                       \
    Instruction inst = READ_INST();                                            \
    int target = GET_A(inst);                                                  \
    Value value = R(GET_B(inst));                                              \
    int32_t length;                                                            \
    if (IS_STRING(value)) {                                                    \
        length = AS_STRING(value)->length;                                     \
    } else if (IS_ARRAY(value)) {                                              \
        length = AS_ARRAY(value)->count;                                       \
    } else if (IS_DICT(value)) {                                               \
        length = AS_DICT(value)->count;                                        \
    } else {                                                                   \
        SAVE_FRAME();                                                          \
        len_type_error(vm, MG_LEN_ANY, value);                                 \
        return INTERPRET_RUNTIME_ERROR;                                        \
    }                                                                          \
    Value lhs = R(target);                                                     \
    if (__builtin_expect(IS_NUMBER(lhs), 1)) {                          \
        R(target) = NUMBER_VAL(AS_DOUBLE(lhs) operator (double)length);        \
    } else if (IS_INT(lhs)) {                                    \
        R(target) = int_or_number((long long)AS_INT(lhs) operator (long long)length); \
    } else if (IS_NUMERIC(lhs)) {                                              \
        R(target) = NUMBER_VAL(AS_NUMBER(lhs) operator (double)length);        \
    } else {                                                                   \
        SAVE_FRAME();                                                          \
        operand_type_error(vm, false, lhs, INT_VAL(length));                   \
        return INTERPRET_RUNTIME_ERROR;                                        \
    }                                                                          \
    DISPATCH();                                                                \
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADDLOCAL_LEN:
#endif
LOCAL_LEN_UPDATE(LBL_ADDLOCAL_LEN, +)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUBLOCAL_LEN:
#endif
LOCAL_LEN_UPDATE(LBL_SUBLOCAL_LEN, -)

#undef LOCAL_LEN_UPDATE

#define LOCAL_MULI_UPDATE(label, op)                                      \
label: {                                                                  \
    Instruction inst = READ_INST();                                        \
    int target = GET_A(inst);                                              \
    Value vt = R(target);                                                  \
    Value vs = R(GET_B(inst));                                             \
    int imm = GET_sC(inst);                                                \
    STORE_IF_NUMBER(target, AS_DOUBLE(vt) op (AS_DOUBLE(vs) * (double)imm)); \
    if (__builtin_expect(IS_INT(vt), 1)) {                                 \
        long long _base = (long long)AS_INT(vt);                           \
        if (__builtin_expect(IS_INT(vs), 1)) {                             \
            R(target) = int_or_number(_base op ((long long)AS_INT(vs) * (long long)imm)); \
            DISPATCH();                                                    \
        } else if (IS_NUMBER(vs)) {                                        \
            R(target) = NUMBER_VAL((double)_base op (AS_DOUBLE(vs) * (double)imm)); \
            DISPATCH();                                                    \
        }                                                                  \
    } else if (__builtin_expect(IS_NUMBER(vt), 1)) {                       \
        double base = AS_DOUBLE(vt);                                       \
        if (__builtin_expect(IS_INT(vs), 1)) {                             \
            R(target) = NUMBER_VAL(base op ((double)AS_INT(vs) * (double)imm)); \
            DISPATCH();                                                    \
        } else if (IS_NUMBER(vs)) {                                        \
            R(target) = NUMBER_VAL(base op (AS_DOUBLE(vs) * (double)imm)); \
            DISPATCH();                                                    \
        }                                                                  \
    }                                                                      \
    SAVE_FRAME();                                                          \
    fused_operand_type_error(vm, vs, INT_VAL(imm), false, vt, false);       \
    return INTERPRET_RUNTIME_ERROR;                                         \
}

#define LOCAL_MULK_UPDATE(label, op)                                      \
label: {                                                                  \
    Instruction inst = READ_INST();                                        \
    int target = GET_A(inst);                                              \
    Value vt = R(target);                                                  \
    Value vs = R(GET_B(inst));                                             \
    Value vk = K(GET_C(inst));                                             \
    STORE_IF_NUMBER(target, AS_DOUBLE(vt) op (AS_DOUBLE(vs) * AS_DOUBLE(vk))); \
    if (__builtin_expect(IS_NUMBER(vt) && IS_NUMBER(vk), 1)) {       \
        double base = AS_DOUBLE(vt);                                       \
        double scale = AS_DOUBLE(vk);                                      \
        if (__builtin_expect(IS_INT(vs), 1)) {                             \
            R(target) = NUMBER_VAL(base op ((double)AS_INT(vs) * scale));  \
            DISPATCH();                                                    \
        } else if (IS_NUMBER(vs)) {                                        \
            R(target) = NUMBER_VAL(base op (AS_DOUBLE(vs) * scale));       \
            DISPATCH();                                                    \
        }                                                                  \
    } else if (IS_INT(vt) && IS_INT(vk)) {                   \
        long long _base = (long long)AS_INT(vt);                           \
        long long _scale = (long long)AS_INT(vk);                          \
        if (__builtin_expect(IS_INT(vs), 1)) {                             \
            R(target) = int_or_number(_base op ((long long)AS_INT(vs) * _scale)); \
            DISPATCH();                                                    \
        } else if (IS_NUMBER(vs)) {                                        \
            R(target) = NUMBER_VAL((double)_base op (AS_DOUBLE(vs) * (double)_scale)); \
            DISPATCH();                                                    \
        }                                                                  \
    } else if (IS_NUMERIC(vt) && IS_NUMERIC(vs) && IS_NUMERIC(vk)) {      \
        R(target) = NUMBER_VAL(AS_NUMBER(vt) op (AS_NUMBER(vs) * AS_NUMBER(vk))); \
        DISPATCH();                                                        \
    }                                                                      \
    SAVE_FRAME();                                                          \
    fused_operand_type_error(vm, vs, vk, false, vt, false);                 \
    return INTERPRET_RUNTIME_ERROR;                                         \
}

#define LOCAL_DIVI_UPDATE(label, op)                                      \
label: {                                                                  \
    Instruction inst = READ_INST();                                        \
    int target = GET_A(inst);                                              \
    Value vt = R(target);                                                  \
    Value vs = R(GET_B(inst));                                             \
    double divisor = (double)GET_sC(inst);                                 \
    STORE_IF_NUMBER(target, AS_DOUBLE(vt) op (AS_DOUBLE(vs) / divisor));   \
    if (__builtin_expect(IS_NUMBER(vt), 1)) {                      \
        double base = AS_DOUBLE(vt);                                       \
        if (__builtin_expect(IS_INT(vs), 1)) {                             \
            R(target) = NUMBER_VAL(base op ((double)AS_INT(vs) / divisor)); \
            DISPATCH();                                                    \
        } else if (IS_NUMBER(vs)) {                                        \
            R(target) = NUMBER_VAL(base op (AS_DOUBLE(vs) / divisor));     \
            DISPATCH();                                                    \
        }                                                                  \
    } else if (IS_INT(vt)) {                                \
        double base = (double)AS_INT(vt);                                  \
        if (__builtin_expect(IS_INT(vs), 1)) {                             \
            R(target) = NUMBER_VAL(base op ((double)AS_INT(vs) / divisor)); \
            DISPATCH();                                                    \
        } else if (IS_NUMBER(vs)) {                                        \
            R(target) = NUMBER_VAL(base op (AS_DOUBLE(vs) / divisor));     \
            DISPATCH();                                                    \
        }                                                                  \
    } else if (IS_NUMERIC(vt) && IS_NUMERIC(vs)) {                         \
        R(target) = NUMBER_VAL(AS_NUMBER(vt) op (AS_NUMBER(vs) / divisor)); \
        DISPATCH();                                                        \
    }                                                                      \
    SAVE_FRAME();                                                          \
    fused_operand_type_error(vm, vs, NUMBER_VAL(divisor), false,            \
                             vt, false);                                    \
    return INTERPRET_RUNTIME_ERROR;                                         \
}

#define LOCAL_MODI_UPDATE(label, op)                                      \
label: {                                                                  \
    Instruction inst = READ_INST();                                        \
    int target = GET_A(inst);                                              \
    Value vt = R(target);                                                  \
    Value vs = R(GET_B(inst));                                             \
    int divisor = GET_sC(inst);                                            \
    int32_t remainder;                                                     \
    if (__builtin_expect(quick_remainder(vs, divisor, &remainder), 1)) {   \
        STORE_IF_NUMBER(target, AS_DOUBLE(vt) op (double)remainder);       \
    }                                                                      \
    if (IS_INT(vt) && IS_INT(vs) && divisor != 0) {                        \
        int32_t mod_result = int32_mod_immediate_nonzero(AS_INT(vs), divisor); \
        R(target) = int_or_number((long long)AS_INT(vt) op (long long)mod_result); \
        DISPATCH();                                                        \
    }                                                                      \
    double rhs;                                                            \
    if (__builtin_expect(IS_INT(vs) && divisor != 0, 1)) {                 \
        rhs = (double)int32_mod_immediate_nonzero(AS_INT(vs), divisor);    \
    } else if (IS_NUMERIC(vs)) {                                           \
        rhs = number_mod_i(AS_NUMBER(vs), divisor);                        \
    } else {                                                               \
        SAVE_FRAME();                                                      \
        operand_type_error(vm, false, vs, INT_VAL(divisor));                \
        return INTERPRET_RUNTIME_ERROR;                                     \
    }                                                                      \
    if (__builtin_expect(IS_NUMBER(vt), 1)) {                              \
        R(target) = NUMBER_VAL(AS_DOUBLE(vt) op rhs);                      \
    } else if (IS_INT(vt)) {                                               \
        R(target) = NUMBER_VAL((double)AS_INT(vt) op rhs);                 \
    } else {                                                               \
        SAVE_FRAME();                                                      \
        operand_type_error(vm, false, vt, NUMBER_VAL(rhs));                 \
        return INTERPRET_RUNTIME_ERROR;                                     \
    }                                                                      \
    DISPATCH();                                                            \
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADDLOCAL_MULI:
#endif
LOCAL_MULI_UPDATE(LBL_ADDLOCAL_MULI, +)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUBLOCAL_MULI:
#endif
LOCAL_MULI_UPDATE(LBL_SUBLOCAL_MULI, -)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADDLOCAL_MULK:
#endif
LOCAL_MULK_UPDATE(LBL_ADDLOCAL_MULK, +)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUBLOCAL_MULK:
#endif
LOCAL_MULK_UPDATE(LBL_SUBLOCAL_MULK, -)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADDLOCAL_DIVI:
#endif
LOCAL_DIVI_UPDATE(LBL_ADDLOCAL_DIVI, +)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUBLOCAL_DIVI:
#endif
LOCAL_DIVI_UPDATE(LBL_SUBLOCAL_DIVI, -)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADDLOCAL_MODI:
#endif
LOCAL_MODI_UPDATE(LBL_ADDLOCAL_MODI, +)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUBLOCAL_MODI:
#endif
LOCAL_MODI_UPDATE(LBL_SUBLOCAL_MODI, -)

#undef LOCAL_MULI_UPDATE
#undef LOCAL_MULK_UPDATE
#undef LOCAL_DIVI_UPDATE
#undef LOCAL_MODI_UPDATE

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_CALL:
#endif
LBL_CALL: {
    Instruction inst = READ_INST();
    int base = GET_A(inst);
    int arg_count = GET_B(inst);
    int expected = GET_C(inst) - 1;
    Value callee = R(base);

    if (__builtin_expect(IS_CLOSURE(callee), 1)) {
        CALL_CLOSURE_FAST(AS_CLOSURE(callee), base, arg_count, expected);
    }

    SAVE_FRAME();

    if (IS_NATIVE(callee)) {
        ObjNative *native = AS_NATIVE(callee);
        if (native->arity >= 0 && native->arity != arg_count) {
            native_arity_error(vm, native, arg_count);
            return INTERPRET_RUNTIME_ERROR;
        }
        SWITCH_IN_LOOP(native, base, arg_count, expected);
        vm->native_return_count = 0;
        Value result = invoke_native(vm, native, arg_count, &slots[base + 1]);
        if (vm->last_error_message[0] != '\0') return INTERPRET_RUNTIME_ERROR;
        frame = &vm->frames[vm->frame_count - 1];
        slots = frame->slots;
        ip = frame->ip;
        k = frame->closure->function->chunk.constants;
        STORE_NATIVE_RESULT(native, base, expected, result);
        if (vm->yield_requested) goto coroutine_yielded;
        DISPATCH();
    }

    if (IS_FFI(callee)) {
        ObjFFI *ffi = AS_FFI(callee);
        if (ffi->arity != arg_count) {
            ffi_arity_error(vm, ffi, arg_count);
            return INTERPRET_RUNTIME_ERROR;
        }
        double (*fn1)(double) = (double (*)(double))ffi->c_function;
        double (*fn2)(double, double) = (double (*)(double, double))ffi->c_function;
        Value result = NULL_VAL;
        if (ffi->arity == 1) {
            double v1;
            if (!ffi_read_number_arg(vm, ffi, 0, slots[base + 1], &v1)) return INTERPRET_RUNTIME_ERROR;
            result = NUMBER_VAL(fn1(v1));
        } else if (ffi->arity == 2) {
            double v1;
            double v2;
            if (!ffi_read_number_arg(vm, ffi, 0, slots[base + 1], &v1)) return INTERPRET_RUNTIME_ERROR;
            if (!ffi_read_number_arg(vm, ffi, 1, slots[base + 2], &v2)) return INTERPRET_RUNTIME_ERROR;
            result = NUMBER_VAL(fn2(v1, v2));
        } else {
            vm_runtime_error(vm, "The C function %s takes %d parameters, but 1 or 2 are supported.", ffi->name->chars, ffi->arity);
            return INTERPRET_RUNTIME_ERROR;
        }
        frame = &vm->frames[vm->frame_count - 1];
        slots = frame->slots;
        ip = frame->ip;
        k = frame->closure->function->chunk.constants;
        STORE_SINGLE_RESULT(base, expected, result);
        DISPATCH();
    }

    if (IS_STRUCT(callee)) {
        ObjStruct *klass = AS_STRUCT_OBJ(callee);
        if (__builtin_expect(arg_count > klass->field_count, 0)) {
            struct_arity_error(vm, klass, arg_count);
            return INTERPRET_RUNTIME_ERROR;
        }
        ObjInstance *inst_obj = new_instance(vm, klass);
        for (int i = 0; i < arg_count; i++) {
            inst_obj->fields[i] = slots[base + 1 + i];
        }
        STORE_SINGLE_RESULT(base, expected, OBJ_VAL(inst_obj));
        LOAD_FRAME();
        DISPATCH();
    }

    call_type_error(vm, callee);
    return INTERPRET_RUNTIME_ERROR;
}

/* --- Return --- */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_RETURN:
#endif
LBL_RETURN: {
    Instruction inst = READ_INST();
    /* Most functions return one value or none, the caller keeps one or none,
       and nothing captured a variable of the function. */
    if (__builtin_expect(GET_B(inst) <= 1 && (unsigned)frame->expected_returns <= 1 &&
                         (!vm->open_upvalues || vm->open_upvalues->location < slots), 1)) {
        Value result = GET_B(inst) ? R(GET_A(inst)) : NULL_VAL;
        /* The caller's register for the result, which is free when it keeps
           none. */
        Value *dest = slots;
        vm->stack_top = frame->caller_stack_top;
        vm->frame_count--;
        frame--;
        slots = frame->slots;
        ip = frame->ip;
        k = frame->closure->function->chunk.constants;
        *dest = result;
        DISPATCH();
    }
    int first = GET_A(inst);
    int ret_count = GET_B(inst);
    if (ret_count == 0) {
        /* An implicit return: null in R[A], a register the compiler keeps
           for it, so nothing else (no captured variable) lives there. */
        R(first) = NULL_VAL;
        ret_count = 1;
    }
    RETURN_VALUES(first, ret_count);
}

/* --- Data Structures --- */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_NEWARRAY:
#endif
LBL_NEWARRAY: {
    Instruction inst = READ_INST();
    int count = GET_C(inst);
    int room = count > 0 ? count : (int)GET_B(inst);
    ObjArray *arr = new_array_with_room(vm, room);
    arr->count = count;
    const Value *from = &R(GET_B(inst));
    for (int i = 0; i < count; i++) arr->items[i] = from[i];
    R(GET_A(inst)) = OBJ_VAL(arr);
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ARRAY_PUSH:
#endif
LBL_ARRAY_PUSH: {
    Instruction inst = READ_INST();
    Value arr_val = R(GET_A(inst));
    if (__builtin_expect(!IS_ARRAY(arr_val), 0)) {
        SAVE_FRAME();
        argument_type_error(vm, "push", "an array", arr_val);
        return INTERPRET_RUNTIME_ERROR;
    }
    ObjArray *arr = AS_ARRAY(arr_val);
    if (__builtin_expect(arr->capacity >= arr->count + 1, 1)) {
        Value value = R(GET_B(inst));
        arr->items[arr->count++] = value;
        gc_write_barrier_slot(vm, (Obj *)arr, arr->count, arr->count - 1, value);
    } else {
        array_push(vm, arr, R(GET_B(inst)));
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GETINDEX:
#endif
LBL_GETINDEX: {
    Instruction inst = READ_INST();
    Value obj = R(GET_B(inst));
    Value idx = R(GET_C(inst));

    if (__builtin_expect(IS_ARRAY(obj), 1)) {
        ObjArray *arr = AS_ARRAY(obj);
        int i;
        if (__builtin_expect(index_from_double(AS_DOUBLE(idx), arr->count, &i), 1)) {
            R(GET_A(inst)) = arr->items[i];
            DISPATCH();
        }
        if (IS_INT(idx) && (uint32_t)AS_INT(idx) < (uint32_t)arr->count) {
            R(GET_A(inst)) = arr->items[AS_INT(idx)];
            DISPATCH();
        }
        R(GET_A(inst)) = NULL_VAL;
    } else if (IS_DICT(obj) && IS_STRING(idx)) {
        Value val;
        if (dict_get_field(AS_DICT(obj), AS_STRING(idx), &val)) {
            R(GET_A(inst)) = val;
        } else {
            R(GET_A(inst)) = NULL_VAL;
        }
    } else if (IS_DICT(obj)) {
        Value val;
        R(GET_A(inst)) = dict_get_value(AS_DICT(obj), idx, &val) ? val : NULL_VAL;
    } else if (IS_STRING(obj) && IS_NUMERIC(idx)) {
        ObjString *str = AS_STRING(obj);
        int i;
        if (whole_to_int(idx, &i) && i >= 0 && i < str->length) {
            SAVE_FRAME();
            R(GET_A(inst)) = OBJ_VAL(copy_string(vm, string_byte_at(vm, str, i), 1));
            LOAD_FRAME();
        } else {
            R(GET_A(inst)) = NULL_VAL;
        }
    } else {
        R(GET_A(inst)) = NULL_VAL;
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GETINDEX_TRY:
#endif
LBL_GETINDEX_TRY: {
    Instruction inst = READ_INST();
    int dest = GET_A(inst);
    Value obj = R(GET_B(inst));
    Value idx = R(GET_C(inst));
    Value result = NULL_VAL;
    bool ok = false;

    if (IS_ARRAY(obj)) {
        int i;
        if (whole_to_int(idx, &i) && i >= 0 && i < AS_ARRAY(obj)->count) {
            result = AS_ARRAY(obj)->items[i];
            ok = true;
        }
    } else if (IS_DICT(obj)) {
        if (IS_STRING(idx)) {
            ok = dict_get_field(AS_DICT(obj), AS_STRING(idx), &result);
        } else {
            ok = dict_get_value(AS_DICT(obj), idx, &result);
        }
    } else if (IS_STRING(obj)) {
        ObjString *str = AS_STRING(obj);
        int i;
        if (whole_to_int(idx, &i) && i >= 0 && i < str->length) {
            SAVE_FRAME();
            result = OBJ_VAL(copy_string(vm, string_byte_at(vm, str, i), 1));
            LOAD_FRAME();
            ok = true;
        }
    }

    if (ok) {
        R(dest) = result;
        R(dest + 1) = NULL_VAL;
        DISPATCH();
    }

    SAVE_FRAME();
    Value err = lookup_error_value(vm, obj, idx);
    LOAD_FRAME();
    R(dest) = NULL_VAL;
    R(dest + 1) = err;
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SETINDEX:
#endif
LBL_SETINDEX: {
    Instruction inst = READ_INST();
    Value obj = R(GET_A(inst));
    Value idx = R(GET_B(inst));
    Value val = R(GET_C(inst));

    if (__builtin_expect(IS_ARRAY(obj), 1)) {
        int i;
        ObjArray *arr = AS_ARRAY(obj);
        if (__builtin_expect(index_from_double(AS_DOUBLE(idx), arr->count, &i), 1) ||
            (IS_INT(idx) && (uint32_t)(i = AS_INT(idx)) < (uint32_t)arr->count)) {
            arr->items[i] = val;
            gc_write_barrier_slot(vm, (Obj *)arr, arr->count, i, val);
            DISPATCH();
        }
        if (__builtin_expect(!IS_NUMERIC(idx), 0)) {
            SAVE_FRAME();
            index_type_error(vm, idx);
            return INTERPRET_RUNTIME_ERROR;
        }
        if (!whole_to_int(idx, &i) || i < 0) {
            SAVE_FRAME();
            index_range_error(vm, idx);
            return INTERPRET_RUNTIME_ERROR;
        }
        if (vm->memory_limit != 0) {
            SAVE_FRAME();
            if (memory_limit_refuses(vm, sizeof(Value) * ((size_t)i - (size_t)arr->count + 1))) {
                return INTERPRET_RUNTIME_ERROR;
            }
        }
        while (arr->count <= i) {
            array_push(vm, arr, NULL_VAL);
        }
        arr->items[i] = val;
        gc_write_barrier_slot(vm, (Obj *)arr, arr->count, i, val);
    } else if (IS_DICT(obj)) {
        if (__builtin_expect(AS_DICT(obj)->read_only, 0)) {
            SAVE_FRAME();
            enum_write_error(vm, idx);
            return INTERPRET_RUNTIME_ERROR;
        }
        if (__builtin_expect(IS_STRING(idx), 1)) {
            dict_set(vm, AS_DICT(obj), AS_STRING(idx), val);
        } else if (dict_key_is_valid(idx)) {
            dict_set_value(vm, AS_DICT(obj), idx, val);
        } else {
            SAVE_FRAME();
            dict_key_error(vm, NULL, idx);
            return INTERPRET_RUNTIME_ERROR;
        }
    } else {
        SAVE_FRAME();
        index_set_type_error(vm, obj);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_NEWDICT:
#endif
LBL_NEWDICT: {
    Instruction inst = READ_INST();
    ObjDict *dict = new_dict_with_room(vm, GET_B(inst));
    R(GET_A(inst)) = OBJ_VAL(dict);
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SEALDICT:
#endif
LBL_SEALDICT: {
    Instruction inst = READ_INST();
    Value dict = R(GET_A(inst));
    if (IS_DICT(dict)) AS_DICT(dict)->read_only = true;
    DISPATCH();
}

/* --- Field Access --- */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GETFIELD:
#endif
LBL_GETFIELD: {
    Instruction inst = READ_INST();
    Value obj = R(GET_B(inst));
    ObjString *name = AS_STRING(K(GET_C(inst)));

    if (IS_INSTANCE(obj)) {
        ObjInstance *inst_obj = AS_INSTANCE(obj);
        ObjStruct *klass = inst_obj->klass;
        uint32_t field_slot = (((uint32_t)(uintptr_t)klass) ^ ((uint32_t)(uintptr_t)name >> 4)) &
                              (FIELD_IC_SIZE - 1);
        FieldICEntry *field_ic = &vm->field_ic[field_slot];
        if (__builtin_expect(field_ic->klass == klass && field_ic->name == name, 1)) {
            R(GET_A(inst)) = inst_obj->fields[field_ic->index];
            DISPATCH();
        }
        Value idx_val;
        if (table_get(&klass->field_index, name, &idx_val)) {
            int idx = (int)AS_NUMBER(idx_val);
            field_ic->klass = klass;
            field_ic->name = name;
            field_ic->index = idx;
            R(GET_A(inst)) = inst_obj->fields[idx];
            DISPATCH();
        }
    }
    field_obj = obj;
    field_name = name;
    field_dest = GET_A(inst);
    goto field_get_generic;
}

    /* The sum and the write that follow (see followed_by_field_update() in
       serialize.c), done at once when both numbers are doubles. */
    #define TRY_FIELD_UPDATE(instance, field_index, words_to_skip) do {            \
        Instruction math = *ip;                                                   \
        OpCode math_op = (OpCode)GET_OPCODE(math);                                \
        Value *field = &(instance)->fields[(field_index)];                        \
        Value amount = math_op == OP_ADD || math_op == OP_SUB                      \
            ? R(GET_C(math)) : NUMBER_VAL((double)GET_sC(math));                  \
        double updated = math_op == OP_ADD || math_op == OP_ADDI                  \
            ? AS_DOUBLE(*field) + AS_DOUBLE(amount)                               \
            : AS_DOUBLE(*field) - AS_DOUBLE(amount);                              \
        if (__builtin_expect(updated == updated, 1)) {                            \
            *field = NUMBER_VAL(updated);                                         \
            ip += (words_to_skip);                                                \
            DISPATCH();                                                          \
        }                                                                         \
    } while (0)

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_UPDATEFIELD:
#endif
LBL_UPDATEFIELD: {
    Instruction inst = READ_INST();
    Value obj = R(GET_B(inst));
    ObjString *name = AS_STRING(K(GET_C(inst)));
    if (__builtin_expect(IS_INSTANCE(obj), 1)) {
        ObjInstance *instance = AS_INSTANCE(obj);
        ObjStruct *klass = instance->klass;
        uint32_t slot = (((uint32_t)(uintptr_t)klass) ^ ((uint32_t)(uintptr_t)name >> 4)) &
                        (FIELD_IC_SIZE - 1);
        FieldICEntry *cached = &vm->field_ic[slot];
        if (__builtin_expect(cached->klass == klass && cached->name == name, 1)) {
            TRY_FIELD_UPDATE(instance, cached->index, 2);
        }
    }
    /* Anything else runs the three instructions one by one, this one as a
       GETFIELD, which has the same operands. */
    ip--;
    goto LBL_GETFIELD;
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_UPDATEFIELD_IDX:
#endif
LBL_UPDATEFIELD_IDX: {
    Instruction inst = READ_INST();
    Instruction name_aux = READ_INST();
    ObjString *name = AS_STRING(K(GET_Bx(name_aux)));
    Value obj = R(GET_B(inst));
    int idx = GET_C(inst);
    if (__builtin_expect(IS_INSTANCE(obj), 1)) {
        ObjInstance *instance = AS_INSTANCE(obj);
        ObjStruct *klass = instance->klass;
        if (__builtin_expect(idx < klass->field_count && klass->field_names[idx] == name, 1)) {
            TRY_FIELD_UPDATE(instance, idx, 3);
            R(GET_A(inst)) = instance->fields[idx];
            DISPATCH();
        }
    }
    field_obj = obj;
    field_name = name;
    field_dest = GET_A(inst);
    goto field_get_generic;
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GETFIELD_IDX:
#endif
LBL_GETFIELD_IDX: {
    /* The compiler emits this when R[B] should be an instance of a known
       struct. The AUX name guards the slot; anything else goes by name. */
    Instruction inst = READ_INST();
    Instruction name_aux = READ_INST();
    ObjString *name = AS_STRING(K(GET_Bx(name_aux)));
    Value obj = R(GET_B(inst));
    int idx = GET_C(inst);
    if (__builtin_expect(IS_INSTANCE(obj), 1)) {
        ObjInstance *inst_obj = AS_INSTANCE(obj);
        ObjStruct *klass = inst_obj->klass;
        if (__builtin_expect(idx < klass->field_count && klass->field_names[idx] == name, 1)) {
            R(GET_A(inst)) = inst_obj->fields[idx];
            DISPATCH();
        }
    }
    field_obj = obj;
    field_name = name;
    field_dest = GET_A(inst);
    goto field_get_generic;
}

/* Field reads the fast paths above could not serve: struct fields by name,
   methods, dict keys, error fields and native handle methods. */
field_get_generic: {
    Value obj = field_obj;
    ObjString *name = field_name;
    int dest = field_dest;

    if (IS_INSTANCE(obj)) {
        ObjInstance *inst_obj = AS_INSTANCE(obj);
        ObjStruct *klass = inst_obj->klass;
        Value idx_val;
        if (table_get(&klass->field_index, name, &idx_val)) {
            R(dest) = inst_obj->fields[(int)AS_NUMBER(idx_val)];
            DISPATCH();
        }
        uint32_t method_slot = (((uint32_t)(uintptr_t)klass >> 3) ^ ((uint32_t)(uintptr_t)name >> 5)) &
                               (METHOD_IC_SIZE - 1);
        MethodICEntry *method_ic = &vm->method_ic[method_slot];
        if (__builtin_expect(method_ic->klass == klass && method_ic->name == name, 1)) {
            R(dest) = method_ic->method;
            DISPATCH();
        }
        Value method;
        if (dict_get(klass->methods, name, &method)) {
            method_ic->klass = klass;
            method_ic->name = name;
            method_ic->method = method;
            R(dest) = method;
            DISPATCH();
        }
        R(dest) = NULL_VAL;
    } else if (IS_DICT(obj)) {
        Value val;
        if (dict_get_field(AS_DICT(obj), name, &val)) {
            R(dest) = val;
        } else {
            R(dest) = NULL_VAL;
        }
    } else if (IS_ERROR_OBJ(obj)) {
        ObjError *err = AS_ERROR(obj);
        if (name->length == 4 && memcmp(name->chars, "kind", 4) == 0) {
            R(dest) = err->kind ? OBJ_VAL(err->kind) : NULL_VAL;
        } else if (name->length == 7 && memcmp(name->chars, "message", 7) == 0) {
            R(dest) = err->message ? OBJ_VAL(err->message) : NULL_VAL;
        } else if (name->length == 4 && memcmp(name->chars, "file", 4) == 0) {
            R(dest) = err->file ? OBJ_VAL(err->file) : NULL_VAL;
        } else if (name->length == 4 && memcmp(name->chars, "line", 4) == 0) {
            R(dest) = INT_VAL(err->line);
        } else if (name->length == 8 && memcmp(name->chars, "function", 8) == 0) {
            R(dest) = err->function ? OBJ_VAL(err->function) : NULL_VAL;
        } else if (name->length == 4 && memcmp(name->chars, "hint", 4) == 0) {
            R(dest) = err->hint ? OBJ_VAL(err->hint) : NULL_VAL;
        } else if (name->length == 6 && memcmp(name->chars, "report", 6) == 0) {
            SAVE_FRAME();
            R(dest) = formatted_string(vm, obj);
            if (vm->last_error_message[0] != '\0') return INTERPRET_RUNTIME_ERROR;
            LOAD_FRAME();
        } else {
            R(dest) = NULL_VAL;
        }
    } else if (IS_NATIVE_HANDLE(obj)) {
        Value method;
        if (dict_get(AS_NATIVE_HANDLE(obj)->methods, name, &method)) {
            R(dest) = method;
        } else {
            R(dest) = NULL_VAL;
        }
    } else {
        R(dest) = NULL_VAL;
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GETFIELD_TRY:
#endif
LBL_GETFIELD_TRY: {
    Instruction inst = READ_INST();
    int dest = GET_A(inst);
    Value obj = R(GET_B(inst));
    ObjString *name = AS_STRING(K(GET_C(inst)));
    Value result = NULL_VAL;

    if (__builtin_expect(IS_DICT(obj), 1)) {
        if (dict_get_field(AS_DICT(obj), name, &result)) {
            R(dest) = result;
            R(dest + 1) = NULL_VAL;
            DISPATCH();
        }
    } else if (IS_INSTANCE(obj)) {
        ObjInstance *inst_obj = AS_INSTANCE(obj);
        ObjStruct *klass = inst_obj->klass;
        uint32_t field_slot = (((uint32_t)(uintptr_t)klass) ^ ((uint32_t)(uintptr_t)name >> 4)) &
                              (FIELD_IC_SIZE - 1);
        FieldICEntry *field_ic = &vm->field_ic[field_slot];
        if (__builtin_expect(field_ic->klass == klass && field_ic->name == name, 1)) {
            R(dest) = inst_obj->fields[field_ic->index];
            R(dest + 1) = NULL_VAL;
            DISPATCH();
        }
        Value idx_val;
        if (table_get(&klass->field_index, name, &idx_val)) {
            int idx = (int)AS_NUMBER(idx_val);
            field_ic->klass = klass;
            field_ic->name = name;
            field_ic->index = idx;
            R(dest) = inst_obj->fields[idx];
            R(dest + 1) = NULL_VAL;
            DISPATCH();
        }
    } else if (IS_NATIVE_HANDLE(obj)) {
        if (dict_get(AS_NATIVE_HANDLE(obj)->methods, name, &result)) {
            R(dest) = result;
            R(dest + 1) = NULL_VAL;
            DISPATCH();
        }
    }

    SAVE_FRAME();
    Value err = field_lookup_error_value(vm, obj, name);
    LOAD_FRAME();
    R(dest) = NULL_VAL;
    R(dest + 1) = err;
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GETFIELD_PROP:
#endif
LBL_GETFIELD_PROP: {
    Instruction inst = READ_INST();
    int dest = GET_A(inst);
    Value obj = R(GET_B(inst));
    ObjString *name = AS_STRING(K(GET_C(inst)));
    Value result = NULL_VAL;

    if (__builtin_expect(IS_DICT(obj), 1)) {
        if (dict_get_field(AS_DICT(obj), name, &result)) {
            R(dest) = result;
            SKIP_ERROR_TEST();
            DISPATCH();
        }
    } else if (IS_INSTANCE(obj)) {
        ObjInstance *inst_obj = AS_INSTANCE(obj);
        ObjStruct *klass = inst_obj->klass;
        uint32_t field_slot = (((uint32_t)(uintptr_t)klass) ^ ((uint32_t)(uintptr_t)name >> 4)) &
                              (FIELD_IC_SIZE - 1);
        FieldICEntry *field_ic = &vm->field_ic[field_slot];
        if (__builtin_expect(field_ic->klass == klass && field_ic->name == name, 1)) {
            R(dest) = inst_obj->fields[field_ic->index];
            SKIP_ERROR_TEST();
            DISPATCH();
        }
        Value idx_val;
        if (table_get(&klass->field_index, name, &idx_val)) {
            int idx = (int)AS_NUMBER(idx_val);
            field_ic->klass = klass;
            field_ic->name = name;
            field_ic->index = idx;
            R(dest) = inst_obj->fields[idx];
            SKIP_ERROR_TEST();
            DISPATCH();
        }
    } else if (IS_NATIVE_HANDLE(obj)) {
        if (dict_get(AS_NATIVE_HANDLE(obj)->methods, name, &result)) {
            R(dest) = result;
            SKIP_ERROR_TEST();
            DISPATCH();
        }
    }

    SAVE_FRAME();
    Value err = field_lookup_error_value(vm, obj, name);
    LOAD_FRAME();
    R(dest) = NULL_VAL;
    FAIL_TO_ERROR_TEST(err);
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SETFIELD:
#endif
LBL_SETFIELD: {
    Instruction inst = READ_INST();
    Value obj = R(GET_A(inst));
    ObjString *name = AS_STRING(K(GET_B(inst)));
    Value val = R(GET_C(inst));

    if (IS_INSTANCE(obj)) {
        ObjInstance *inst_obj = AS_INSTANCE(obj);
        ObjStruct *klass = inst_obj->klass;
        uint32_t field_slot = (((uint32_t)(uintptr_t)klass) ^ ((uint32_t)(uintptr_t)name >> 4)) &
                              (FIELD_IC_SIZE - 1);
        FieldICEntry *field_ic = &vm->field_ic[field_slot];
        if (__builtin_expect(field_ic->klass == klass && field_ic->name == name, 1)) {
            inst_obj->fields[field_ic->index] = val;
            gc_write_barrier(vm, (Obj *)inst_obj, val);
            DISPATCH();
        }
    }
    field_obj = obj;
    field_name = name;
    field_value = val;
    goto field_set_generic;
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SETFIELD_IDX:
#endif
LBL_SETFIELD_IDX: {
    /* The compiler emits this when R[A] should be an instance of a known
       struct. The AUX name guards the slot; anything else goes by name. */
    Instruction inst = READ_INST();
    ObjString *name = AS_STRING(K(GET_Bx(READ_INST())));
    Value obj = R(GET_A(inst));
    Value val = R(GET_B(inst));
    int idx = GET_C(inst);
    if (__builtin_expect(IS_INSTANCE(obj), 1)) {
        ObjInstance *inst_obj = AS_INSTANCE(obj);
        ObjStruct *klass = inst_obj->klass;
        if (__builtin_expect(idx < klass->field_count && klass->field_names[idx] == name, 1)) {
            inst_obj->fields[idx] = val;
            gc_write_barrier(vm, (Obj *)inst_obj, val);
            DISPATCH();
        }
    }
    field_obj = obj;
    field_name = name;
    field_value = val;
    goto field_set_generic;
}

/* GETFIELD and SETFIELD for a name constant past index 255, which the 8-bit
   operand cannot hold: the name comes from the AUX word. Only functions with
   that many constants use them, so they take the by-name paths directly. */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_GETFIELD_W:
#endif
LBL_GETFIELD_W: {
    Instruction inst = READ_INST();
    field_name = AS_STRING(K(GET_Bx(READ_INST())));
    field_obj = R(GET_B(inst));
    field_dest = GET_A(inst);
    goto field_get_generic;
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SETFIELD_W:
#endif
LBL_SETFIELD_W: {
    Instruction inst = READ_INST();
    field_name = AS_STRING(K(GET_Bx(READ_INST())));
    field_obj = R(GET_A(inst));
    field_value = R(GET_B(inst));
    goto field_set_generic;
}

/* Field writes the fast paths above could not serve: struct fields by name
   (filling the cache), methods added to a struct, and dict keys. */
field_set_generic: {
    Value obj = field_obj;
    ObjString *name = field_name;
    Value val = field_value;

    if (IS_INSTANCE(obj)) {
        ObjInstance *inst_obj = AS_INSTANCE(obj);
        ObjStruct *klass = inst_obj->klass;
        Value idx_val;
        if (table_get(&klass->field_index, name, &idx_val)) {
            int idx = (int)AS_NUMBER(idx_val);
            uint32_t field_slot = (((uint32_t)(uintptr_t)klass) ^ ((uint32_t)(uintptr_t)name >> 4)) &
                                  (FIELD_IC_SIZE - 1);
            FieldICEntry *field_ic = &vm->field_ic[field_slot];
            field_ic->klass = klass;
            field_ic->name = name;
            field_ic->index = idx;
            inst_obj->fields[idx] = val;
            gc_write_barrier(vm, (Obj *)inst_obj, val);
            DISPATCH();
        }
        SAVE_FRAME();
        struct_field_error(vm, klass, name);
        return INTERPRET_RUNTIME_ERROR;
    } else if (IS_STRUCT(obj)) {
        /* Setting a method on a struct definition */
        ObjStruct *klass = AS_STRUCT_OBJ(obj);
        dict_set(vm, klass->methods, name, val);
        uint32_t method_slot = (((uint32_t)(uintptr_t)klass >> 3) ^ ((uint32_t)(uintptr_t)name >> 5)) &
                               (METHOD_IC_SIZE - 1);
        vm->method_ic[method_slot].klass = klass;
        vm->method_ic[method_slot].name = name;
        vm->method_ic[method_slot].method = val;
    } else if (IS_DICT(obj)) {
        if (__builtin_expect(AS_DICT(obj)->read_only, 0)) {
            SAVE_FRAME();
            enum_write_error(vm, OBJ_VAL(name));
            return INTERPRET_RUNTIME_ERROR;
        }
        dict_set(vm, AS_DICT(obj), name, val);
    } else {
        SAVE_FRAME();
        field_set_type_error(vm, obj, name);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

/* --- Iterators --- */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ITER_PREP:
#endif
LBL_ITER_PREP: {
    Instruction inst = READ_INST();
    Value iterable = R(GET_B(inst));
    if (__builtin_expect(!IS_ARRAY(iterable) && !IS_DICT(iterable), 0)) {
        SAVE_FRAME();
        iterate_type_error(vm, iterable);
        return INTERPRET_RUNTIME_ERROR;
    }
    /* R[A] is the position in the iterable, which is in R[A - 1]. R[A - 2]
       is how many keys a dict had been given when the loop started. */
    R(GET_A(inst) - 2) =
        INT_VAL(IS_DICT(iterable) ? (int32_t)AS_DICT(iterable)->keys_added : 0);
    R(GET_A(inst)) = INT_VAL(0);
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ITER_NEXT:
#endif
LBL_ITER_NEXT: {
    /* Two words: ITER_NEXT A B C, then the JMP that leaves the loop. While
       items remain the JMP is skipped; at the end, or when the value is not
       iterable, it runs as the next instruction. C = 1 when the loop names
       two variables. */
    Instruction inst = READ_INST();
    int var_reg = GET_A(inst);
    int iter_reg = GET_B(inst);
    Value position = R(iter_reg);
    if (__builtin_expect(IS_INT(position) && IS_ARRAY(R(iter_reg - 1)) && !GET_C(inst), 1)) {
        ObjArray *array = AS_ARRAY(R(iter_reg - 1));
        uint32_t next = (uint32_t)AS_INT(position);
        if (__builtin_expect(next < (uint32_t)array->count, 1)) {
            R(var_reg) = array->items[next];
            R(iter_reg) = INT_VAL((int32_t)(next + 1));
            ip++;
            DISPATCH();
        }
    }
    int idx;
    if (!numeric_to_int(position, &idx) || idx < 0) {
        SAVE_FRAME();
        vm_runtime_error(vm, "Iterator state is invalid.");
        return INTERPRET_RUNTIME_ERROR;
    }

    /* The iterable is in the register before the iterator state */
    Value iterable = R(iter_reg - 1);

    if (IS_ARRAY(iterable)) {
        ObjArray *arr = AS_ARRAY(iterable);
        if (idx >= arr->count) {
            DISPATCH();
        }
        if (GET_C(inst)) {
            /* for index, item in array */
            R(var_reg) = INT_VAL(idx);
            R(var_reg + 1) = arr->items[idx];
        } else {
            R(var_reg) = arr->items[idx];
        }
        R(iter_reg) = INT_VAL(idx + 1);
    } else if (IS_DICT(iterable)) {
        ObjDict *dict = AS_DICT(iterable);
        if (__builtin_expect(R(iter_reg - 2) != INT_VAL((int32_t)dict->keys_added), 0)) {
            SAVE_FRAME();
            dict_grew_error(vm);
            return INTERPRET_RUNTIME_ERROR;
        }
        while (idx < dict->entry_count &&
               dict->entries[idx].key == DICT_DELETED_KEY) {
            idx++;
        }
        if (idx >= dict->entry_count) {
            DISPATCH();
        }
        R(var_reg) = dict->entries[idx].key;
        R(var_reg + 1) = dict->entries[idx].value;
        R(iter_reg) = INT_VAL(idx + 1);
    } else {
        DISPATCH();
    }
    ip++;
    DISPATCH();
}

/* --- Fused Ternary Arithmetic --- */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADDSUB:
#endif
LBL_ADDSUB: {
    Instruction inst = READ_INST();
    Instruction aux = READ_INST();
    int a = GET_A(inst);
    Value vb = R(GET_B(inst));
    Value vc = R(GET_C(inst));
    Value vd = R(GET_Bx(aux));
    STORE_IF_NUMBER(a, AS_DOUBLE(vb) + AS_DOUBLE(vc) - AS_DOUBLE(vd));
    if (IS_INT(vb) && IS_INT(vc) && IS_INT(vd)) {
        R(a) = int_or_number((long long)AS_INT(vb) + (long long)AS_INT(vc) - (long long)AS_INT(vd));
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc) && IS_NUMERIC(vd)) {
        R(a) = NUMBER_VAL(AS_NUMBER(vb) + AS_NUMBER(vc) - AS_NUMBER(vd));
    } else {
        SAVE_FRAME();
        fused_operand_type_error(vm, vb, vc, true, vd, false);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUBADD:
#endif
LBL_SUBADD: {
    Instruction inst = READ_INST();
    Instruction aux = READ_INST();
    int a = GET_A(inst);
    Value vb = R(GET_B(inst));
    Value vc = R(GET_C(inst));
    Value vd = R(GET_Bx(aux));
    STORE_IF_NUMBER(a, AS_DOUBLE(vb) - AS_DOUBLE(vc) + AS_DOUBLE(vd));
    if (IS_INT(vb) && IS_INT(vc) && IS_INT(vd)) {
        R(a) = int_or_number((long long)AS_INT(vb) - (long long)AS_INT(vc) + (long long)AS_INT(vd));
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc) && IS_NUMERIC(vd)) {
        R(a) = NUMBER_VAL(AS_NUMBER(vb) - AS_NUMBER(vc) + AS_NUMBER(vd));
    } else {
        SAVE_FRAME();
        fused_operand_type_error(vm, vb, vc, false, vd, false);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MULADD:
#endif
LBL_MULADD: {
    Instruction inst = READ_INST();
    Instruction aux = READ_INST();
    int a = GET_A(inst);
    Value vb = R(GET_B(inst));
    Value vc = R(GET_C(inst));
    Value vd = R(GET_Bx(aux));
    STORE_IF_NUMBER(a, AS_DOUBLE(vb) * AS_DOUBLE(vc) + AS_DOUBLE(vd));
    if (IS_INT(vb) && IS_INT(vc) && IS_INT(vd)) {
        R(a) = int_or_number((long long)AS_INT(vb) * (long long)AS_INT(vc) + (long long)AS_INT(vd));
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc) && IS_NUMERIC(vd)) {
        R(a) = NUMBER_VAL(AS_NUMBER(vb) * AS_NUMBER(vc) + AS_NUMBER(vd));
    } else {
        SAVE_FRAME();
        fused_operand_type_error(vm, vb, vc, false, vd, false);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_MULSUB:
#endif
LBL_MULSUB: {
    Instruction inst = READ_INST();
    Instruction aux = READ_INST();
    int a = GET_A(inst);
    Value vb = R(GET_B(inst));
    Value vc = R(GET_C(inst));
    Value vd = R(GET_Bx(aux));
    STORE_IF_NUMBER(a, AS_DOUBLE(vb) * AS_DOUBLE(vc) - AS_DOUBLE(vd));
    if (IS_INT(vb) && IS_INT(vc) && IS_INT(vd)) {
        R(a) = int_or_number((long long)AS_INT(vb) * (long long)AS_INT(vc) - (long long)AS_INT(vd));
    } else if (IS_NUMERIC(vb) && IS_NUMERIC(vc) && IS_NUMERIC(vd)) {
        R(a) = NUMBER_VAL(AS_NUMBER(vb) * AS_NUMBER(vc) - AS_NUMBER(vd));
    } else {
        SAVE_FRAME();
        fused_operand_type_error(vm, vb, vc, false, vd, false);
        return INTERPRET_RUNTIME_ERROR;
    }
    DISPATCH();
}

/* --- Fused Comparison-of-Sum --- */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADD_GT_TEST:
#endif
LBL_ADD_GT_TEST: {
    Instruction inst = READ_INST();
    Value va = R(GET_A(inst));
    Value vb = R(GET_B(inst));
    bool result;
    if (!numeric_sum_greater(va, vb, GET_sC(inst), false, &result)) {
        SAVE_FRAME();
        fused_operand_type_error(vm, va, vb, true, INT_VAL(GET_sC(inst)), true);
        return INTERPRET_RUNTIME_ERROR;
    }
    INLINE_TEST_RESULT(result);
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_ADD_GE_TEST:
#endif
LBL_ADD_GE_TEST: {
    Instruction inst = READ_INST();
    Value va = R(GET_A(inst));
    Value vb = R(GET_B(inst));
    bool result;
    if (!numeric_sum_greater(va, vb, GET_sC(inst), true, &result)) {
        SAVE_FRAME();
        fused_operand_type_error(vm, va, vb, true, INT_VAL(GET_sC(inst)), true);
        return INTERPRET_RUNTIME_ERROR;
    }
    INLINE_TEST_RESULT(result);
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUB_GT_TEST:
#endif
LBL_SUB_GT_TEST: {
    Instruction inst = READ_INST();
    Value va = R(GET_A(inst));
    Value vb = R(GET_B(inst));
    int imm = GET_sC(inst);
    bool result;
    double difference = AS_DOUBLE(va) - AS_DOUBLE(vb);
    if (__builtin_expect(difference == difference, 1)) {
        INLINE_TEST_RESULT(difference > (double)imm);
    }
    if (IS_INT(va) && IS_INT(vb)) {
        result = (long long)AS_INT(va) - (long long)AS_INT(vb) > (long long)imm;
    } else if (IS_NUMERIC(va) && IS_NUMERIC(vb)) {
        result = (AS_NUMBER(va) - AS_NUMBER(vb)) > (double)imm;
    } else {
        SAVE_FRAME();
        fused_operand_type_error(vm, va, vb, false, INT_VAL(imm), true);
        return INTERPRET_RUNTIME_ERROR;
    }
    INLINE_TEST_RESULT(result);
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_SUB_GE_TEST:
#endif
LBL_SUB_GE_TEST: {
    Instruction inst = READ_INST();
    Value va = R(GET_A(inst));
    Value vb = R(GET_B(inst));
    int imm = GET_sC(inst);
    bool result;
    double difference = AS_DOUBLE(va) - AS_DOUBLE(vb);
    if (__builtin_expect(difference == difference, 1)) {
        INLINE_TEST_RESULT(difference >= (double)imm);
    }
    if (IS_INT(va) && IS_INT(vb)) {
        result = (long long)AS_INT(va) - (long long)AS_INT(vb) >= (long long)imm;
    } else if (IS_NUMERIC(va) && IS_NUMERIC(vb)) {
        result = (AS_NUMBER(va) - AS_NUMBER(vb)) >= (double)imm;
    } else {
        SAVE_FRAME();
        fused_operand_type_error(vm, va, vb, false, INT_VAL(imm), true);
        return INTERPRET_RUNTIME_ERROR;
    }
    INLINE_TEST_RESULT(result);
}

/* --- Misc --- */
#if !defined(__GNUC__) && !defined(__clang__)
    case OP_AUX:
#endif
LBL_AUX: {
    (void)READ_INST();
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_CLOSE_UPVAL:
#endif
LBL_CLOSE_UPVAL: {
    Instruction inst = READ_INST();
    close_upvalues(vm, &slots[GET_A(inst)]);
    DISPATCH();
}

#if !defined(__GNUC__) && !defined(__clang__)
    case OP_NEWSTRUCT:
#endif
LBL_NEWSTRUCT: {
    Instruction inst = READ_INST();
    ObjString *name = AS_STRING(K(GET_Bx(inst)));
    /* It roots the struct on the stack, which can move the stack. */
    SAVE_FRAME();
    ObjStruct *s = new_struct(vm, name);
    LOAD_FRAME();

    /* Read field count from next pseudo-instruction */
    Instruction fc_inst = READ_INST();
    int field_count = GET_OPCODE(fc_inst);
    s->field_count = field_count;
    s->field_names = (ObjString **)malloc(sizeof(ObjString *) * field_count);
    if (field_count > 0 && !s->field_names) {
        SAVE_FRAME();
        vm_runtime_error(vm, "Out of memory allocating struct fields.");
        return INTERPRET_RUNTIME_ERROR;
    }
    vm_track_allocation(vm, sizeof(ObjString *) * (size_t)field_count);

    /* Read field name constant indices */
    for (int i = 0; i < field_count; i++) {
        Instruction fn_inst = READ_INST();
        int fk = GET_Bx(fn_inst);
        s->field_names[i] = AS_STRING(K(fk));
        table_set(&s->field_index, s->field_names[i], NUMBER_VAL(i));
    }

    R(GET_A(inst)) = OBJ_VAL(s);
    DISPATCH();
}

#if defined(__GNUC__) || defined(__clang__)
LBL_INVALID_OPCODE:
    SAVE_FRAME();
    vm_runtime_error(vm, "Invalid bytecode opcode %u.",
                     (unsigned)GET_OPCODE(*ip));
    return INTERPRET_RUNTIME_ERROR;
#else
    default:
        SAVE_FRAME();
        vm_runtime_error(vm, "Invalid bytecode opcode %u.",
                         (unsigned)GET_OPCODE(*ip));
        return INTERPRET_RUNTIME_ERROR;
    } /* end switch */
#endif

    /* coroutine.resume and yield change to the other context and go on in this
       loop. What they cannot do here, such as an error or a yield to C code,
       their native functions do. The countdown is stored, so that code which
       only resumes failing coroutines still reaches the check for interrupts. */
switch_coroutine: {
    Value *args = &R(switch_base + 1);
    ContextSlot *entered = entered_in_loop(vm);
    if (switch_native->function == native_coroutine_resume) {
        ObjCoroutine *co = coroutine_to_enter(vm, switch_arg_count, args);
        if (co) {
            vm->interrupt_counter = interrupt_counter;
            GO_ON_IN_FRAME(enter_coroutine(vm, co, switch_base, switch_expected));
            DISPATCH();
        }
    } else if (entered) {
        CallFrame *caller = leave_coroutine(vm, entered, COROUTINE_SUSPENDED, args,
                                            switch_arg_count);
        for (int i = 0; i < switch_expected; i++) R(switch_base + i) = NULL_VAL;
        GO_ON_IN_FRAME(caller);
        DISPATCH();
    }
    vm->native_return_count = 0;
    Value result = switch_native->function(vm, switch_arg_count, args);
    if (vm->last_error_message[0] != '\0') return INTERPRET_RUNTIME_ERROR;
    LOAD_FRAME();
    STORE_NATIVE_RESULT(switch_native, switch_base, switch_expected, result);
    if (vm->yield_requested) goto coroutine_yielded;
    DISPATCH();
}
    /* A coroutine gives the VM back: to its caller in this loop, or to the C
       code that started the loop for it. */
coroutine_yielded: {
    ContextSlot *entered = entered_in_loop(vm);
    vm->interrupt_counter = interrupt_counter;
    if (!entered) return INTERPRET_YIELD;
    GO_ON_IN_FRAME(leave_coroutine(vm, entered, COROUTINE_SUSPENDED, vm->yield_values,
                                   vm->yield_count));
    DISPATCH();
}
bottom_frame_returned: {
    ContextSlot *entered = entered_in_loop(vm);
    vm->interrupt_counter = interrupt_counter;
    if (!entered) return INTERPRET_OK;
    GO_ON_IN_FRAME(leave_coroutine(vm, entered, COROUTINE_DEAD, vm->yield_values,
                                   vm->yield_count));
    DISPATCH();
}

    #undef READ_INST
    #undef DISPATCH
    #undef R
    #undef K
    #undef SAVE_FRAME
    #undef LOAD_FRAME
    #undef GO_ON_IN_FRAME
    #undef CHECK_INTERRUPT
    #undef STORE_COMPARISON_RESULT
    #undef STORE_SINGLE_RESULT
    #undef STORE_NATIVE_RESULT
    #undef SWITCH_IN_LOOP
}

/* Runs the current frame until it returns, yields or fails. An error in a
   coroutine that the loop entered itself goes to the code that resumed it. */
static InterpretResult vm_execute(VM *vm) {
    /* What a host made before this run (see protect_unrooted in gc.c). */
    if (!vm->calling_native) vm->host_to = vm->young_count;
    for (;;) {
        InterpretResult result = run_dispatch_loop(vm);
        if (result != INTERPRET_RUNTIME_ERROR) return result;
        ContextSlot *entered = entered_in_loop(vm);
        if (!entered) return result;
        leave_failed_coroutine(vm, entered);
    }
}

/* Runs the function in the first frame as a call that counts, so a deadline or a
   cancel also stops short functions that C code runs one after another, such as
   tasks that queue each other. */
static InterpretResult execute_call(VM *vm) {
    if (--vm->interrupt_counter <= 0 && vm_tick(vm)) return INTERPRET_RUNTIME_ERROR;
    return vm_execute(vm);
}

/* ========================================================================
 * Public API
 * ======================================================================== */
VM *vm_new(void) {
    VM *vm = (VM *)malloc(sizeof(VM));
    if (!vm) return NULL;
    vm_init(vm);
    return vm;
}

void vm_delete(VM *vm) {
    if (!vm) return;
    vm_free(vm);
    free(vm);
}

bool vm_set_global_value(VM *vm, const char *name, Value value) {
    if (!vm || !name) return false;
    vm_push(vm, value);
    ObjString *key = copy_string(vm, name, (int)strlen(name));
    table_set(&vm->globals, key, value);
    vm_pop(vm);
    return true;
}

bool vm_get_global_value(VM *vm, const char *name, Value *out) {
    if (!vm || !name || !out) return false;
    ObjString *key = copy_string(vm, name, (int)strlen(name));
    return table_get(&vm->globals, key, out);
}

void vm_register_native(VM *vm, const char *name, NativeFn function, int arity,
                        void *userdata, void (*userdata_finalizer)(void *)) {
    if (!vm || !name || !function || arity < -1 || arity > 255) return;
    define_native_with_userdata(vm, name, function, arity, userdata,
                                userdata_finalizer, true);
}

ObjFFI *vm_register_ffi(VM *vm, const char *name, void *c_func, int arity) {
    if (!vm || !name || !c_func || (arity != 1 && arity != 2)) return NULL;
    ObjString *key = copy_string(vm, name, (int)strlen(name));
    vm_push(vm, OBJ_VAL(key));
    ObjFFI *ffi = new_ffi(vm, c_func, key, arity);
    vm_push(vm, OBJ_VAL(ffi));
    table_set(&vm->globals, key, OBJ_VAL(ffi));
    vm_pop(vm);
    vm_pop(vm);
    return ffi;
}

ObjNativeHandle *vm_new_native_handle(VM *vm, const char *type_name, void *data,
                                      NativeHandleFinalizer finalizer) {
    if (!vm || !type_name) return NULL;
    ObjString *type = copy_string(vm, type_name, (int)strlen(type_name));
    vm_push(vm, OBJ_VAL(type));
    ObjNativeHandle *handle = new_native_handle(vm, type, data, finalizer);
    vm_pop(vm);
    return handle;
}

bool vm_native_handle_set_method(VM *vm, ObjNativeHandle *handle, const char *name,
                                 NativeFn function, int arity,
                                 void *userdata, void (*userdata_finalizer)(void *)) {
    if (!vm || !handle || !name || !function || arity < -1 || arity > 255) return false;
    vm_push(vm, OBJ_VAL(handle));
    ObjString *key = copy_string(vm, name, (int)strlen(name));
    vm_push(vm, OBJ_VAL(key));
    ObjNative *native = new_native(vm, function, key, arity);
    native->userdata = userdata;
    native->userdata_finalizer = userdata_finalizer;
    vm_push(vm, OBJ_VAL(native));
    dict_set(vm, handle->methods, key, OBJ_VAL(native));
    vm_pop(vm);
    vm_pop(vm);
    vm_pop(vm);
    return true;
}

void *vm_native_handle_data(Value value, const char *type_name) {
    if (!IS_NATIVE_HANDLE(value)) return NULL;
    ObjNativeHandle *handle = AS_NATIVE_HANDLE(value);
    if (type_name && handle->type_name &&
        strcmp(handle->type_name->chars, type_name) != 0) {
        return NULL;
    }
    return handle->data;
}

Value vm_native_handle_value(ObjNativeHandle *handle) {
    return handle ? OBJ_VAL(handle) : NULL_VAL;
}

bool vm_add_module_path(VM *vm, const char *directory) {
    if (!vm || !directory || directory[0] == '\0') return false;
    if (vm->module_path_count == vm->module_path_capacity) {
        int capacity = vm->module_path_capacity < 4 ? 4 : vm->module_path_capacity * 2;
        char **paths = (char **)realloc(vm->module_paths, sizeof(char *) * (size_t)capacity);
        if (!paths) return false;
        vm->module_paths = paths;
        vm->module_path_capacity = capacity;
    }
    size_t length = strlen(directory);
    char *copy = (char *)malloc(length + 1);
    if (!copy) return false;
    memcpy(copy, directory, length + 1);
    vm->module_paths[vm->module_path_count++] = copy;
    return true;
}

void vm_clear_module_paths(VM *vm) {
    if (!vm) return;
    for (int i = 0; i < vm->module_path_count; i++) {
        free(vm->module_paths[i]);
    }
    vm->module_path_count = 0;
}

void vm_set_module_resolver(VM *vm, MgModuleResolver resolver, void *userdata) {
    if (!vm) return;
    vm->module_resolver = resolver;
    vm->module_resolver_userdata = resolver ? userdata : NULL;
}

bool vm_provide_module(VM *vm, const char *canonical_name, const char *source,
                       size_t length) {
    if (!vm || !canonical_name || (!source && length > 0)) return false;
    char *name = mg_format("%s", canonical_name);
    char *text = malloc(length + 1);
    if (!name || !text) {
        free(name);
        free(text);
        return false;
    }
    if (length > 0) memcpy(text, source, length);
    text[length] = '\0';
    free(vm->provided_module_name);
    free(vm->provided_module_source);
    vm->provided_module_name = name;
    vm->provided_module_source = text;
    return true;
}

bool vm_forget_module(VM *vm, const char *canonical_name) {
    if (!vm) return false;
    Value cache = NULL_VAL;
    if (!vm_get_global_value(vm, "@modules", &cache) || !IS_DICT(cache)) return false;
    ObjDict *modules = AS_DICT(cache);
    if (!canonical_name) {
        bool had_modules = modules->count > 0;
        ObjDict *empty = new_dict(vm);
        vm_set_global_value(vm, "@modules", OBJ_VAL(empty));
        return had_modules;
    }
    ObjString *key = copy_string(vm, canonical_name, (int)strlen(canonical_name));
    return dict_delete(modules, key);
}

static bool is_absolute_path(const char *path) {
    if (path[0] == '/' || path[0] == '\\') return true;
#ifdef _WIN32
    if (isalpha((unsigned char)path[0]) && path[1] == ':') return true;
#endif
    return false;
}

/* Tries dir/path, then dir/path.mg when allowed. An empty dir means the
   working directory. */
static bool try_module_candidate(const char *dir, size_t dir_length, const char *path,
                                 bool try_mg_extension, char *out, size_t out_size) {
    bool needs_separator = dir_length > 0 &&
                           dir[dir_length - 1] != '/' && dir[dir_length - 1] != '\\';
    int written = snprintf(out, out_size, "%.*s%s%s", (int)dir_length, dir,
                           needs_separator ? "/" : "", path);
    if (written < 0 || (size_t)written >= out_size) return false;
    if (mg_file_exists(out, true)) return true;
    if (!try_mg_extension || (size_t)written + 3 >= out_size) return false;
    memcpy(out + written, ".mg", 4);
    return mg_file_exists(out, true);
}

/* True when a path has a ".." segment, which could leave a module directory. */
static bool path_has_parent_segment(const char *path) {
    const char *segment = path;
    for (const char *p = path;; p++) {
        if (*p == '/' || *p == '\\' || *p == '\0') {
            if (p - segment == 2 && segment[0] == '.' && segment[1] == '.') return true;
            if (*p == '\0') return false;
            segment = p + 1;
        }
    }
}

bool vm_resolve_module_path(VM *vm, const char *importer, const char *path,
                            bool try_mg_extension, char *out, size_t out_size) {
    if (!path || !out || out_size == 0) return false;
    if (vm && vm->sandboxed) {
        /* Only directories the host added, and nothing that leaves them. */
        if (is_absolute_path(path) || path_has_parent_segment(path)) return false;
        for (int i = 0; i < vm->module_path_count; i++) {
            const char *dir = vm->module_paths[i];
            if (try_module_candidate(dir, strlen(dir), path, try_mg_extension, out, out_size)) {
                return true;
            }
        }
        return false;
    }
    if (is_absolute_path(path)) {
        return try_module_candidate("", 0, path, try_mg_extension, out, out_size);
    }
    /* Pseudo names such as "<script>" or "<stdin>" have no directory. */
    if (importer && importer[0] != '\0' && importer[0] != '<') {
        const char *slash = strrchr(importer, '/');
        const char *backslash = strrchr(importer, '\\');
        if (!slash || (backslash && backslash > slash)) slash = backslash;
        if (slash &&
            try_module_candidate(importer, (size_t)(slash - importer + 1), path,
                                 try_mg_extension, out, out_size)) {
            return true;
        }
    }
    if (vm) {
        for (int i = 0; i < vm->module_path_count; i++) {
            const char *dir = vm->module_paths[i];
            if (try_module_candidate(dir, strlen(dir), path, try_mg_extension, out, out_size)) {
                return true;
            }
        }
    }
    return try_module_candidate("", 0, path, try_mg_extension, out, out_size);
}

/* Keeps the errors of a failed compile for vm_compile_error, makes the first
   one the last error, and prints them all unless the VM keeps errors quiet. */
static MG_NOINLINE void report_compile_errors(VM *vm, MgDiagnostic *errors, int count) {
    for (int i = 0; i < count; i++) {
        /* Paths print with '/' everywhere, as in runtime errors. */
        char *file = errors[i].file ? normalized_path_dup(errors[i].file) : NULL;
        if (file) {
            free(errors[i].file);
            errors[i].file = file;
        }
        char *related = errors[i].related_file ? normalized_path_dup(errors[i].related_file)
                                               : NULL;
        if (related) {
            free(errors[i].related_file);
            errors[i].related_file = related;
        }
    }
    mg_diag_free(vm->compile_errors, vm->compile_error_count);
    vm->compile_errors = errors;
    vm->compile_error_count = count;

    const MgDiagnostic *first = &errors[0];
    set_error_text(&vm->last_error_message, mg_format("%s", first->message ? first->message : ""),
                   error_text_out_of_memory);
    snprintf(vm->last_error_kind, sizeof(vm->last_error_kind), "CompileError");
    clear_error_place(vm);
    vm->last_error_line = first->line;
    vm->last_error_column = first->column;
    vm->last_error_length = first->length;
    if (first->file) set_error_text(&vm->last_error_file, mg_format("%s", first->file), no_error_text);
    if (first->hint) set_error_text(&vm->last_error_hint, mg_format("%s", first->hint), no_error_text);

    if (vm->suppress_error_output) return;
    fflush(stdout);
    for (int i = 0; i < count; i++) {
        if (i > 0) fputc('\n', stderr);
        mg_diag_print(stderr, &errors[i], "error", vm->color_errors);
    }
}

static bool has_exports(const ASTNode *ast) {
    for (int i = 0; i < ast->as.block.stmts.count; i++) {
        if (ast->as.block.stmts.nodes[i]->type == NODE_EXPORT) return true;
    }
    return false;
}

/* Compiles a script or an entry of a session, or with `only_check` any file. */
static ObjFunction *compile_source(VM *vm, const char *source, const char *name,
                                   MgSession *session, bool only_check) {
    /* Top-level code always has a name (as with vm_compile), so traces can
       tell it from an anonymous function, which has none. */
    if (!name || !name[0]) name = "<script>";
    vm_clear_error(vm);
    MgDiagSource frame;
    mg_diag_begin(&frame, source, name);
    ObjFunction *function = NULL;
    bool had_error = false;
    ASTNode *ast = parse(source, &had_error);
    if (session) {
        /* !strict has no effect: the type checker sees one entry only. */
        if (!had_error) {
            optimize_ast(ast);
            function = mg_session_compile(session, ast, name);
        }
    } else if (!had_error && mg_typecheck_file(vm, ast, name)) {
        optimize_ast(ast);
        function = only_check && has_exports(ast)
                       ? mg_compile_module(vm, ast, name, (int)strlen(name))
                       : compile_named(vm, ast, name, (int)strlen(name));
    }
    if (!session || !function) ast_free(ast);
    mg_diag_end(&frame);
    if (!frame.outer) {
        mg_forget_read_modules();
        int count = 0;
        MgDiagnostic *errors = mg_diag_take(&count);
        if (count > 0) {
            function = NULL;
            report_compile_errors(vm, errors, count);
        }
    }
    if (vm->memory_limit_reported) return NULL;
    return function;
}

ObjFunction *vm_compile_named(VM *vm, const char *source, const char *name) {
    return vm && source ? compile_source(vm, source, name, NULL, false) : NULL;
}

ObjFunction *mg_check_file(VM *vm, const char *source, const char *name) {
    return compile_source(vm, source, name, NULL, true);
}

InterpretResult mg_session_run(MgSession *session, const char *source, Value *results,
                               int max_results, int *result_count) {
    if (result_count) *result_count = 0;
    VM *vm = mg_session_vm(session);
    int number = mg_session_keep_source(session, source);
    char name[32];
    snprintf(name, sizeof(name), SESSION_ENTRY_NAME, number);
    ObjFunction *function = compile_source(vm, mg_session_source(session, number), name, session,
                                           false);
    if (!function) return INTERPRET_COMPILE_ERROR;
    ObjClosure *closure = mg_session_closure(session, function);
    int count = 0;
    MgSession *outer = running_session;
    running_session = session;
    InterpretResult result = vm_call(vm, OBJ_VAL(closure), 0, NULL, results, max_results, &count);
    running_session = outer;
    mg_session_keep_names(session);
    if (count > max_results) count = max_results;
    while (count > 0 && IS_NULL(results[count - 1])) count--;
    if (result_count) *result_count = count;
    return result;
}

ObjFunction *vm_compile(VM *vm, const char *source) {
    return vm_compile_named(vm, source, "<script>");
}

static InterpretResult vm_run_closure(VM *vm, ObjClosure *closure, bool is_task) {
    ObjFunction *function = closure->function;
    int reg_need = function->reg_count > 0 ? function->reg_count : MAX_REGISTERS;

    ensure_stack(vm, reg_need);
    clear_stack_range(vm, 0, reg_need);
    vm->stack[0] = OBJ_VAL(closure);
    vm->stack_size = reg_need;
    vm->stack_top = reg_need;

    CallFrame *frame = &vm->frames[0];
    frame->closure = closure;
    frame->ip = function->chunk.code;
    frame->slots = vm->stack;
    frame->expected_returns = BOTTOM_FRAME;
    frame->caller_stack_top = 0;
    vm->frame_count = 1;

    return is_task ? execute_call(vm) : vm_execute(vm);
}

InterpretResult vm_run_function(VM *vm, ObjFunction *function) {
    if (!vm || !function) return INTERPRET_RUNTIME_ERROR;
    vm_clear_error(vm);
    vm->yield_requested = false;
    vm->yield_count = 0;
    vm->native_return_count = 0;
    /* Root the function while allocating its closure. */
    vm_push(vm, OBJ_VAL(function));
    ObjClosure *closure = new_closure(vm, function);
    vm_pop(vm);

    InterpretResult result = vm_run_closure(vm, closure, false);

    while (result == INTERPRET_OK && vm->task_queue.count > 0) {
        ObjClosure *task = vm->task_queue.items[0];
        memmove(vm->task_queue.items, vm->task_queue.items + 1,
            sizeof(ObjClosure *) * (vm->task_queue.count - 1));
        vm->task_queue.count--;
        result = vm_run_closure(vm, task, true);
    }

    close_upvalues(vm, vm->stack);
    if (result != INTERPRET_OK) {
        vm->task_queue.count = 0;
    }
    vm->yield_requested = false;
    vm->yield_count = 0;
    vm->native_return_count = 0;
    vm->calling_native = NULL;
    clear_stack_range(vm, 0, vm->stack_top);
    vm->stack_size = 0;
    vm->stack_top = 0;
    vm->frame_count = 0;
    return result;
}

/* After a host call or resume between runs, the closures queued with
   task.run run, as they do after a script. A failure drops the rest. */
static InterpretResult run_queued_tasks(VM *vm) {
    InterpretResult result = INTERPRET_OK;
    while (result == INTERPRET_OK && vm->task_queue.count > 0) {
        ObjClosure *task = vm->task_queue.items[0];
        memmove(vm->task_queue.items, vm->task_queue.items + 1,
                sizeof(ObjClosure *) * (vm->task_queue.count - 1));
        vm->task_queue.count--;
        result = vm_run_closure(vm, task, true);
        close_upvalues(vm, vm->stack);
        clear_stack_range(vm, 0, vm->stack_top);
        vm->stack_size = 0;
        vm->stack_top = 0;
        vm->frame_count = 0;
    }
    if (result != INTERPRET_OK) vm->task_queue.count = 0;
    vm->calling_native = NULL;
    return result;
}

static void copy_call_results(const Value *values, int count, Value *results,
                              int max_results, int *result_count) {
    int written = count < max_results ? count : max_results;
    for (int i = 0; i < written; i++) results[i] = values[i];
    if (result_count) *result_count = count;
}

/* vm_call on a native function: no frame, just the call. */
static InterpretResult call_native_from_host(VM *vm, ObjNative *native, int argc,
                                             Value *args, Value *results,
                                             int max_results, int *result_count) {
    if (native->arity >= 0 && native->arity != argc) {
        native_arity_error(vm, native, argc);
        return INTERPRET_RUNTIME_ERROR;
    }
    /* The native's own multiple results and yield flag must not leak into a
       native that is running vm_call. */
    ObjCoroutine *coroutine = vm->current_coroutine;
    int outer_return_count = vm->native_return_count;
    Value outer_returns[256];
    if (outer_return_count > 0) {
        memcpy(outer_returns, vm->native_return_values, sizeof(Value) * (size_t)outer_return_count);
    }
    vm->current_coroutine = NULL;
    vm->native_return_count = 0;
    ObjNative *outer = enter_native(vm, native);
    Value result = invoke_native_with_stable_args(vm, native, argc, args);
    vm->calling_native = outer;

    InterpretResult status = INTERPRET_OK;
    if (vm->last_error_message[0] != '\0') {
        status = INTERPRET_RUNTIME_ERROR;
    } else if (vm->native_return_count > 0) {
        copy_call_results(vm->native_return_values, vm->native_return_count,
                          results, max_results, result_count);
    } else if (IS_ERROR_OBJ(result)) {
        Value failed[2] = {NULL_VAL, result};
        copy_call_results(failed, 2, results, max_results, result_count);
    } else {
        copy_call_results(&result, 1, results, max_results, result_count);
    }

    vm->current_coroutine = coroutine;
    vm->yield_requested = false;
    vm->native_return_count = outer_return_count;
    if (outer_return_count > 0) {
        memcpy(vm->native_return_values, outer_returns, sizeof(Value) * (size_t)outer_return_count);
    }
    return status;
}

/* Room for the values and the calls of a host call at first. */
#define HOST_CALL_STACK 1024
#define HOST_CALL_FRAMES 16

InterpretResult vm_call(VM *vm, Value callable, int argc, const Value *args,
                        Value *results, int max_results, int *result_count) {
    if (result_count) *result_count = 0;
    if (!vm || argc < 0 || argc >= MAX_REGISTERS || (argc > 0 && !args) ||
        max_results < 0 || (max_results > 0 && !results)) {
        return INTERPRET_RUNTIME_ERROR;
    }
    bool nested = vm->frame_count > 0;
    if (!nested) vm_clear_error(vm);

    /* The arguments may live in memory the call moves or frees, such as the
       stack of the native that is calling. */
    Value arg_copy[MAX_REGISTERS];
    if (argc > 0) memcpy(arg_copy, args, sizeof(Value) * (size_t)argc);

    if (IS_NATIVE(callable)) {
        return call_native_from_host(vm, AS_NATIVE(callable), argc, arg_copy,
                                     results, max_results, result_count);
    }
    if (!IS_CLOSURE(callable)) {
        char what[128];
        describe_value(vm, callable, what, sizeof(what));
        vm_runtime_error(vm, "vm_call() needs a function, but got %s.", what);
        return INTERPRET_RUNTIME_ERROR;
    }
    ObjClosure *closure = AS_CLOSURE(callable);
    ObjFunction *function = closure->function;
    if (function->arity != argc) {
        call_arity_error(vm, function, argc);
        return INTERPRET_RUNTIME_ERROR;
    }
    if (nested && vm->host_call_depth >= MG_MAX_HOST_CALL_DEPTH) {
        vm_runtime_error(vm, "More than %d host calls are nested.", MG_MAX_HOST_CALL_DEPTH);
        return INTERPRET_RUNTIME_ERROR;
    }
    int reg_need = function->reg_count > 0 ? function->reg_count : MAX_REGISTERS;
    if (reg_need < argc + 1) reg_need = argc + 1;

    /* Inside a running script, the call gets its own stack and frames, as a
       coroutine does, and the script's are saved where the GC can see them.
       Between runs the VM's own stack is free. */
    ContextSlot *slot = NULL;
    if (nested) {
        slot = take_context_slot(vm);
        if (slot->stack_capacity < reg_need) {
            int capacity = reg_need < HOST_CALL_STACK ? HOST_CALL_STACK : reg_need;
            slot->stack = (Value *)mg_xrealloc(slot->stack, sizeof(Value) * (size_t)capacity);
            slot->stack_capacity = capacity;
            for (int i = 0; i < capacity; i++) slot->stack[i] = NULL_VAL;
        }
        if (slot->frame_capacity == 0) {
            slot->frames = (CallFrame *)mg_xmalloc(sizeof(CallFrame) * HOST_CALL_FRAMES);
            slot->frame_capacity = HOST_CALL_FRAMES;
        }
        save_vm_context(vm, &slot->saved);
        vm->saved_contexts = &slot->saved;
        vm->stack = slot->stack;
        vm->stack_capacity = slot->stack_capacity;
        vm->frames = slot->frames;
        vm->frame_capacity = slot->frame_capacity;
        vm->open_upvalues = NULL;
        vm->current_coroutine = NULL;
        vm->yield_requested = false;
        vm->native_return_count = 0;
        vm->host_call_depth++;
    } else {
        ensure_stack(vm, reg_need);
    }

    vm->stack[0] = OBJ_VAL(closure);
    for (int i = 0; i < argc; i++) vm->stack[1 + i] = arg_copy[i];
    for (int i = argc + 1; i < reg_need; i++) vm->stack[i] = NULL_VAL;
    vm->stack_size = reg_need;
    vm->stack_top = reg_need;
    CallFrame *frame = &vm->frames[0];
    frame->closure = closure;
    frame->ip = function->chunk.code;
    frame->slots = vm->stack;
    frame->expected_returns = BOTTOM_FRAME;
    frame->caller_stack_top = 0;
    vm->frame_count = 1;
    vm->yield_count = 0;

    bool previous_collect = vm->collect_returns;
    vm->collect_returns = true;
    InterpretResult result = execute_call(vm);
    vm->collect_returns = previous_collect;

    /* yield_values holds the results; keep a rooted copy while queued tasks
       run and the context is restored. */
    Value produced[256];
    int produced_count = result == INTERPRET_OK ? vm->yield_count : 0;
    if (produced_count > 0) {
        memcpy(produced, vm->yield_values, sizeof(Value) * (size_t)produced_count);
    }
    NativeArgRoot produced_root = {produced, produced_count, vm->native_arg_roots};
    vm->native_arg_roots = &produced_root;

    close_upvalues(vm, vm->stack);
    clear_stack_range(vm, 0, vm->stack_size > vm->stack_top ? vm->stack_size : vm->stack_top);
    vm->stack_size = 0;
    vm->stack_top = 0;
    vm->frame_count = 0;
    vm->yield_count = 0;
    vm->yield_requested = false;
    vm->native_return_count = 0;

    if (nested) {
        /* Kept for the next host call, unless this one grew them a lot. */
        slot->stack = vm->stack;
        slot->stack_capacity = vm->stack_capacity;
        slot->frames = vm->frames;
        slot->frame_capacity = vm->frame_capacity;
        if (slot->stack_capacity > 16 * HOST_CALL_STACK) {
            free(slot->stack);
            slot->stack = NULL;
            slot->stack_capacity = 0;
        }
        vm->host_call_depth--;
        vm->saved_contexts = slot->saved.next;
        restore_vm_context(vm, &slot->saved);
        give_back_context_slot(vm, slot);
    } else if (result == INTERPRET_OK) {
        result = run_queued_tasks(vm);
    } else {
        vm->task_queue.count = 0;
    }

    vm->native_arg_roots = produced_root.previous;
    if (result == INTERPRET_OK) {
        copy_call_results(produced, produced_count, results, max_results, result_count);
    }
    return result;
}

InterpretResult vm_resume(VM *vm, Value coroutine, Value *results, int max_results,
                          int *result_count) {
    if (result_count) *result_count = 0;
    if (!vm || max_results < 0 || (max_results > 0 && !results)) {
        return INTERPRET_RUNTIME_ERROR;
    }
    bool nested = vm->frame_count > 0;
    if (!nested) vm_clear_error(vm);
    if (!IS_COROUTINE(coroutine)) {
        char what[128];
        describe_value(vm, coroutine, what, sizeof(what));
        vm_record_error(vm, "TypeError", "vm_resume() needs a coroutine, but got %s.", what);
        return INTERPRET_RUNTIME_ERROR;
    }
    ObjCoroutine *co = AS_COROUTINE(coroutine);
    if (co->state == COROUTINE_DEAD || co->state == COROUTINE_RUNNING) {
        vm_record_error(vm, "StateError", co->state == COROUTINE_DEAD
                                              ? "This coroutine has finished."
                                              : "This coroutine is already running.");
        return INTERPRET_RUNTIME_ERROR;
    }
    if (vm->coroutine_depth >= MG_MAX_COROUTINE_DEPTH) {
        vm_record_error(vm, "StateError", coroutine_depth_message, MG_MAX_COROUTINE_DEPTH);
        return INTERPRET_RUNTIME_ERROR;
    }

    ContextSlot *slot = take_context_slot(vm);
    char *error = NULL;
    InterpretResult result = run_coroutine(vm, co, false, slot, &error);
    free(error);
    if (result == INTERPRET_RUNTIME_ERROR) slot->produced_count = 0;

    NativeArgRoot produced_root = {slot->produced, slot->produced_count, vm->native_arg_roots};
    vm->native_arg_roots = &produced_root;
    if (!nested) {
        if (result == INTERPRET_RUNTIME_ERROR) {
            vm->task_queue.count = 0;
        } else {
            InterpretResult tasks = run_queued_tasks(vm);
            if (tasks != INTERPRET_OK) result = tasks;
        }
    }
    vm->native_arg_roots = produced_root.previous;

    if (result == INTERPRET_OK || result == INTERPRET_YIELD) {
        copy_call_results(slot->produced, slot->produced_count, results, max_results,
                          result_count);
    }
    give_back_context_slot(vm, slot);
    return result;
}

InterpretResult vm_interpret(VM *vm, const char *source) {
    return vm_interpret_named(vm, source, "<script>");
}

InterpretResult vm_interpret_named(VM *vm, const char *source, const char *name) {
    ObjFunction *function = vm_compile_named(vm, source, name);
    if (!function) return INTERPRET_COMPILE_ERROR;
    return vm_run_function(vm, function);
}
