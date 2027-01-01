#ifndef MAGNESIUM_H
#define MAGNESIUM_H

/* ========================================================================
 * The header shared by every source file and by hosts that embed the VM:
 * NaN-boxed values, heap objects, bytecode and the opcode list, the AST,
 * the VM state, and the MG_API embedding functions.
 * ======================================================================== */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <pthread.h>
#endif

#if !defined(__GNUC__) && !defined(__clang__)
#define __builtin_expect(expression, expected) (expression)
#endif

#if defined(__GNUC__) || defined(__clang__)
#define MG_NORETURN __attribute__((noreturn))
#else
#define MG_NORETURN
#endif

/* Configuration */
#define MG_VERSION_MAJOR 1
#define MG_VERSION_MINOR 3
#define MG_VERSION_PATCH 2
#define MG_VERSION_STRING "1.3.2"

#define MAX_REGISTERS   256
#define MAX_CONSTANTS   65536
#define MAX_LOCALS      256
#define MAX_UPVALUES    256
/* Calls that can run at once, and how many a VM has room for at first. */
#define MAX_CALL_FRAMES 10000
#define FRAMES_INIT_SIZE 64
#define STACK_INIT_SIZE 1024
#define GC_HEAP_GROW_FACTOR 2
/* How much a heap grows at least before the next major collection. */
#define GC_MIN_GROWTH_BYTES ((size_t)2 * 1024 * 1024)
/* How much more it may grow after a major collection that freed little. */
#define GC_MAX_EXTRA_GROWTH_BYTES ((size_t)64 * 1024 * 1024)
/* Young bytes that start a minor collection: a quarter of the heap, within
   these limits. A small heap stays in the processor's cache this way, and a
   large one is not looked through too often. A memory limit lowers them. */
#define GC_NURSERY_MIN_BYTES ((size_t)1024 * 1024)
#define GC_NURSERY_BYTES ((size_t)8 * 1024 * 1024)

#define MG_ATOMIC_LOAD_BOOL(flag) atomic_load_explicit(&(flag), memory_order_acquire)
#define MG_ATOMIC_STORE_BOOL(flag, value) atomic_store_explicit(&(flag), (value), memory_order_release)

/* Slab allocator for small heap objects */
#define SLAB_CLASS_COUNT 16
#define SLAB_SIZE        (64 * 1024)  /* 64 KiB per slab */
#define MAX_SLAB_SIZE    1024
#define INT_STR_CACHE_SIZE 1024

typedef struct Slab {
    struct Slab *next;
    uint8_t     *memory;
    int          class_index;
} Slab;

#if defined(_MSC_VER)
#define MG_THREAD_LOCAL __declspec(thread)
#else
#define MG_THREAD_LOCAL _Thread_local
#endif

/* MG_NOINLINE keeps a cold function, or one with a large frame, out of its
   callers. */
#if defined(_MSC_VER)
#define MG_NOINLINE __declspec(noinline)
#define MG_ALWAYS_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define MG_NOINLINE __attribute__((noinline))
#define MG_ALWAYS_INLINE inline __attribute__((always_inline))
#else
#define MG_NOINLINE
#define MG_ALWAYS_INLINE inline
#endif

/* Public embedding ABI. Define MG_BUILD_SHARED while building the shared
 * library, or MG_USE_SHARED when consuming it on Windows. Static builds and
 * the interpreter leave MG_API empty. */
#ifndef MG_API
#if defined(_WIN32) || defined(__CYGWIN__)
#if defined(MG_BUILD_SHARED)
#define MG_API __declspec(dllexport)
#elif defined(MG_USE_SHARED)
#define MG_API __declspec(dllimport)
#else
#define MG_API
#endif
#elif defined(MG_BUILD_SHARED) && (defined(__GNUC__) || defined(__clang__))
#define MG_API __attribute__((visibility("default")))
#else
#define MG_API
#endif
#endif

/* Fatal errors. When the runtime cannot continue, such as when the system
   runs out of memory, it calls the handler set here (on whichever thread
   hit the error), then prints the message to stderr and exits with status
   1. The handler may log, save state or end the process itself; jumping
   out of it (longjmp, a C++ exception) leaves the runtime's state unknown,
   so no VM may be used afterwards. NULL removes it. A VM's own memory
   limit (vm_set_memory_limit) is not fatal: it stops the script with a
   MemoryError. */
typedef void (*MgFatalErrorHandler)(const char *message);
MG_API void mg_set_fatal_error_handler(MgFatalErrorHandler handler);
MG_NORETURN void mg_fatal(const char *message);

/* Versions. MG_VERSION_* above are the header a program was compiled
   against; these report the runtime it runs with, which can be a different
   shared library. mg_version_number() is major * 10000 + minor * 100 + patch,
   like MG_VERSION_NUMBER. A .mgc file loads only in a runtime with the same
   bytecode format; there is no compatibility promise between formats. */
#define MG_VERSION_NUMBER (MG_VERSION_MAJOR * 10000 + MG_VERSION_MINOR * 100 + MG_VERSION_PATCH)
MG_API const char *mg_version(void);
MG_API int mg_version_number(void);
MG_API uint32_t mg_bytecode_format(void);

/* malloc, calloc and realloc that call mg_fatal instead of returning NULL. */
void *mg_xmalloc(size_t size);
void *mg_xcalloc(size_t count, size_t size);
void *mg_xrealloc(void *pointer, size_t size);

/* ========================================================================
 * Forward Declarations
 * ======================================================================== */
typedef struct Obj Obj;
typedef struct ObjString ObjString;
typedef struct ObjArray ObjArray;
typedef struct ObjDict ObjDict;
typedef struct ObjFunction ObjFunction;
typedef struct ObjClosure ObjClosure;
typedef struct ObjUpvalue ObjUpvalue;
typedef struct ObjNative ObjNative;
typedef struct ObjFFI ObjFFI;
typedef struct ObjNativeHandle ObjNativeHandle;
typedef struct ObjStruct ObjStruct;
typedef struct ObjInstance ObjInstance;
typedef struct ObjError ObjError;
typedef struct ObjVMTask ObjVMTask;
typedef struct ObjCoroutine ObjCoroutine;
typedef struct VMRoot VMRoot;
typedef struct NativeArgRoot NativeArgRoot;
typedef struct VM VM;
/* See vm_set_module_resolver. */
typedef bool (*MgModuleResolver)(VM *vm, const char *importer, const char *path,
                                 void *userdata);
/* See vm_set_hook. */
typedef struct {
    uint64_t ticks;        /* the VM's tick count (vm_ticks) */
    const char *function;  /* the running function, named as in error traces */
    const char *file;      /* its source name, or "" */
    int line;              /* the line being run */
    int depth;             /* frames on the call stack */
} MgHookInfo;
typedef bool (*MgHook)(VM *vm, const MgHookInfo *info, void *userdata);

/* ========================================================================
 * Token Types
 * ======================================================================== */
typedef enum {
    /* Single-character tokens */
    TOKEN_LEFT_PAREN, TOKEN_RIGHT_PAREN,
    TOKEN_LEFT_BRACE, TOKEN_RIGHT_BRACE,
    TOKEN_LEFT_BRACKET, TOKEN_RIGHT_BRACKET,
    TOKEN_COMMA, TOKEN_DOT, TOKEN_MINUS, TOKEN_PLUS,
    TOKEN_SEMICOLON, TOKEN_SLASH, TOKEN_STAR, TOKEN_COLON,
    TOKEN_AT, /* @ for globals */
    TOKEN_PERCENT, /* % modulo */
    TOKEN_QUESTION,

    /* One or two character tokens */
    TOKEN_BANG, TOKEN_BANG_EQUAL,
    TOKEN_EQUAL, TOKEN_EQUAL_EQUAL,
    TOKEN_GREATER, TOKEN_GREATER_EQUAL,
    TOKEN_LESS, TOKEN_LESS_EQUAL,
    TOKEN_DOT_DOT, TOKEN_DOT_DOT_EQUAL, /* .. and ..= */
    TOKEN_PLUS_EQUAL, TOKEN_MINUS_EQUAL,
    TOKEN_STAR_EQUAL, TOKEN_SLASH_EQUAL, TOKEN_PERCENT_EQUAL,

    /* Literals */
    TOKEN_IDENTIFIER, TOKEN_STRING, TOKEN_INTERP_STRING, TOKEN_NUMBER,

    /* Keywords */
    TOKEN_AND, TOKEN_AS, TOKEN_BREAK, TOKEN_CATCH, TOKEN_CONST, TOKEN_CONTINUE,
    TOKEN_DEFER, TOKEN_ELSE, TOKEN_ELSEIF, TOKEN_END, TOKEN_ENUM,
    TOKEN_EXPORT, TOKEN_FALSE, TOKEN_FN, TOKEN_FOR,
    TOKEN_IF, TOKEN_IMPORT, TOKEN_IN, TOKEN_LET,
    TOKEN_LOOP, TOKEN_NOT, TOKEN_NULL, TOKEN_OR, TOKEN_RETURN,
    TOKEN_STRUCT, TOKEN_THEN, TOKEN_TRUE, TOKEN_TRY, TOKEN_WHILE,

    TOKEN_AMPERSAND,
    TOKEN_ERROR, TOKEN_EOF,
    TOKEN_COUNT /* sentinel for table sizing */
} MgTokenType;

typedef struct {
    MgTokenType type;
    const char *start;
    int length;
    int line;
} Token;

typedef struct {
    const char *start;
    const char *current;
    int line;
} Scanner;

/* ========================================================================
 * Diagnostics: errors that point into the source text
 *
 * The compiler reports its errors here instead of printing them, so the
 * CLI can show the code with the error marked, the language server can
 * underline the exact text and hosts can read them (vm_compile_error).
 * Lines and columns are 1-based; columns and lengths count bytes. A line
 * or column of 0 means unknown.
 * ======================================================================== */
typedef struct {
    char *file;
    int line;
    int column;
    int length;
    char *message;
    char *label;          /* short text under the marked code, or NULL */
    char *hint;           /* how to fix it, or NULL */
    char *replacement;    /* what the marked code should be, or NULL */
    char *source_line;    /* the text of `line`, or NULL */
    /* A second place that explains the error, such as where an unclosed
       bracket opened. related_file is NULL when there is none. */
    char *related_file;
    int related_line;
    int related_column;
    int related_length;
    char *related_label;
    char *related_source_line;
} MgDiagnostic;

/* The source text being compiled, so errors can find their line and
   column from a pointer into it. Frames nest for imported modules. */
typedef struct MgDiagSource {
    const char *text;
    size_t length;
    const char *file;
    struct MgDiagSource *outer;
    /* The line mg_diag_column() was last asked about, without its line break. */
    const char *line_start;
    const char *line_end;
} MgDiagSource;

void mg_diag_begin(MgDiagSource *frame, const char *text, const char *file);
void mg_diag_end(MgDiagSource *frame);
/* The file being compiled now; its `outer` is the file importing it, and so
   on. NULL when nothing is being compiled. */
const MgDiagSource *mg_diag_innermost(void);
/* Reports an error at `at`, a pointer into the source being compiled, with
   `length` bytes marked. When `at` is not in that source only `line` is
   known. The label, hint and related place below attach to this error. */
void mg_diag_error(const char *at, int length, int line, const char *format, ...);
void mg_diag_label(const char *format, ...);
void mg_diag_hint(const char *format, ...);
/* What the marked code should be, for an editor to offer. It is left out when
   the mark does not cover exactly the `wrong_length` bytes of the wrong name. */
void mg_diag_replacement(const char *text, int length, int wrong_length);
void mg_diag_related(const char *at, int length, int line, const char *format, ...);
/* Stops the calls above from attaching to the last error, for a reporter
   that skipped an error. */
void mg_diag_detach(void);
/* Makes error `index` (counted as mg_diag_count counts) the related place
   of the last error, with its message as the label. */
void mg_diag_related_from(int index);
/* The 1-based byte column of `at` in the source being compiled, or 0. */
int mg_diag_column(const char *at);
int mg_diag_count(void);
/* Drops the errors after the first `count`, for a caller that only tried
   something. */
void mg_diag_forget(int count);
/* Hands over the errors reported since the outermost mg_diag_begin; the
   caller frees them with mg_diag_free. */
MgDiagnostic *mg_diag_take(int *count);
void mg_diag_free(MgDiagnostic *diagnostics, int count);
/* Prints one error the way the CLI shows it: the heading ("error" or a
   kind such as "error[TypeError]"), the place, the marked source line and
   the hint. */
void mg_diag_print(FILE *out, const MgDiagnostic *diagnostic, const char *heading,
                   bool color);
/* `path` as errors show it: relative to the working directory when it is
   inside it, so traces stay short. */
const char *mg_display_path(const char *path);

/* Files. Paths are UTF-8 everywhere. On Windows a path that is not valid
   UTF-8 is taken to be in the system code page. */
FILE *mg_fopen(const char *path, const char *mode);
bool mg_file_exists(const char *path, bool regular_only);
int mg_remove(const char *path);
int mg_rename(const char *from, const char *to);
/* Calls `visit` with the name of each file and directory in a directory. Does
   nothing when it cannot be read. A link to a directory counts as a file, so
   that following directories always ends. */
typedef void (*MgDirectoryVisitor)(const char *name, bool is_directory, void *userdata);
void mg_list_directory(const char *path, MgDirectoryVisitor visit, void *userdata);
/* The working directory, or false when it is unknown or does not fit. */
bool mg_getcwd(char *out, size_t size);
/* Turns `path` into the full path of the file, spelled as on disk, so that a
   file has one name. Leaves it alone when that fails or does not fit. */
void mg_full_path(char *path, size_t size);
#ifdef _WIN32
/* New heap strings, or NULL when out of memory. */
wchar_t *mg_to_wide(const char *text);
char *mg_from_wide(const wchar_t *text);
#endif
/* The name among `candidates` closest to `name`, for a hint, or
   NULL when none is close enough. */
typedef struct {
    const char *name;
    int name_length;
    const char *best;
    int best_length;
    int best_distance;
} MgSuggestion;
void mg_suggest_begin(MgSuggestion *suggestion, const char *name, int length);
void mg_suggest_offer(MgSuggestion *suggestion, const char *candidate, int length);
/* A hint that lists names, such as "Its fields are x, y." or "Its only
   member is Ok.", built a name at a time in declared order. Names past
   about 100 characters are counted instead: "Its fields are a, b and 12
   more." */
typedef struct {
    char text[128];
    int used;
    int listed;
    int count;
} MgNameList;
void mg_names_begin(MgNameList *list);
void mg_names_add(MgNameList *list, const char *name, int length);
/* Writes the hint to `out`, calling the names `singular` or `plural`
   ("field", "fields"). Returns `out`, or NULL when there is nothing to
   list. */
const char *mg_names_hint(const MgNameList *list, const char *singular, const char *plural,
                          char *out, size_t size);

/* ========================================================================
 * Value Representation (NaN-boxing)
 *
 * A Value is one 64-bit word. If the QNAN bits are not all set, it is a
 * double. Otherwise the sign bit picks the kind: clear means null, false,
 * true or a 32-bit int (tag in the low 3 bits, the int in bits 3-34); set
 * means an Obj pointer in the remaining bits.
 * ======================================================================== */
#define QNAN     ((uint64_t)0x7ffc000000000000)
#define SIGN_BIT ((uint64_t)0x8000000000000000)

#define TAG_NULL   1
#define TAG_FALSE  2
#define TAG_TRUE   3
#define TAG_INT    4

typedef uint64_t Value;

typedef union { uint64_t as_bits; double as_num; } ValuePun;

static inline bool IS_INT_VALUE(Value value) {
    return (value & (SIGN_BIT | QNAN | 0x7)) == (QNAN | TAG_INT);
}

static inline int32_t AS_INT_VALUE(Value value) {
    return (int32_t)((value >> 3) & 0xffffffffu);
}

static inline Value NUMBER_VAL(double num) {
    ValuePun p; p.as_num = num; return p.as_bits;
}

static inline Value INT_VAL(int32_t num) {
    return (Value)(QNAN | TAG_INT | ((uint64_t)(uint32_t)num << 3));
}

static inline double AS_NUMBER(Value value) {
    if (IS_INT_VALUE(value)) return (double)AS_INT_VALUE(value);
    ValuePun p; p.as_bits = value; return p.as_num;
}

static inline double AS_DOUBLE(Value value) {
    ValuePun p; p.as_bits = value; return p.as_num;
}

static inline Value NUMBER_AUTO_VAL(double num) {
    if (num >= (double)INT32_MIN && num <= (double)INT32_MAX) {
        int32_t whole = (int32_t)num;
        if ((double)whole == num) return INT_VAL(whole);
    }
    return NUMBER_VAL(num);
}

#define NULL_VAL           ((Value)(uint64_t)(QNAN | TAG_NULL))
#define FALSE_VAL          ((Value)(uint64_t)(QNAN | TAG_FALSE))
#define TRUE_VAL           ((Value)(uint64_t)(QNAN | TAG_TRUE))
#define BOOL_VAL(b)        ((b) ? TRUE_VAL : FALSE_VAL)
#define OBJ_VAL(obj)       (Value)(SIGN_BIT | QNAN | (uint64_t)(uintptr_t)(obj))

#define AS_BOOL(value)     ((value) == TRUE_VAL)
#define AS_OBJ(value)      ((Obj*)(uintptr_t)((value) & ~(SIGN_BIT | QNAN)))

#define IS_INT(value)      IS_INT_VALUE(value)
#define AS_INT(value)      AS_INT_VALUE(value)
#define IS_NUMBER(value)   (((value) & QNAN) != QNAN)
#define IS_NUMERIC(value)  (IS_INT_VALUE(value) || IS_NUMBER(value))
/* NaN equals nothing, itself included (IEEE 754), although every NaN the VM
   makes has the same bits. */
#define IS_NAN_NUMBER(value) (IS_NUMBER(value) && AS_DOUBLE(value) != AS_DOUBLE(value))
#define IS_NULL(value)     ((value) == NULL_VAL)
#define IS_BOOL(value)     (((value) | 1) == TRUE_VAL)
#define IS_OBJ(value)      (((value) & (SIGN_BIT | QNAN)) == (SIGN_BIT | QNAN))

/* Only false and null are falsey */
#define IS_FALSEY(v)       (IS_NULL(v) || (IS_BOOL(v) && !AS_BOOL(v)))

MG_API bool values_equal(Value a, Value b);

MG_API void print_value(Value value);
ObjString *number_text(VM *vm, double number);
int format_number(char *buffer, size_t capacity, double number);
/* Number text always uses '.', whatever the host's C locale (object.c).
   mg_decimal_to_double converts a literal the lexer already checked;
   mg_text_to_number is tonumber's grammar and fails on anything else. */
double mg_decimal_to_double(const char *text, size_t length);
bool mg_text_to_number(const char *text, size_t length, double *out);
/* Formats a value the way print shows it. Returns a NUL-terminated buffer
   the caller frees; *out_length excludes the terminator. */
char *format_value(Value value, size_t *out_length);

/* ========================================================================
 * Heap Object System
 * ======================================================================== */
typedef enum {
    OBJ_STRING,
    OBJ_ARRAY,
    OBJ_DICT,
    OBJ_FUNCTION,
    OBJ_CLOSURE,
    OBJ_UPVALUE,
    OBJ_NATIVE,
    OBJ_FFI,
    OBJ_NATIVE_HANDLE,
    OBJ_STRUCT,
    OBJ_INSTANCE,
    OBJ_ERROR,
    OBJ_VM_TASK,
    OBJ_COROUTINE
} ObjType;

/* The header at the start of every heap object */
struct Obj {
    ObjType type;
    bool is_marked;   /* GC mark bit */
    bool is_old;      /* true = old generation, false = young */
    uint8_t size_class; /* slab class index + 1; 0 = a large object, or a free slot */
    uint8_t gc_age;   /* old: 1 while in the remembered set; young: 1 during a
                         collection that keeps it for native code */
};

/* An item of an old array, or an entry of an old dict. */
typedef struct {
    Obj *object;
    int slot;
} RememberedSlot;

/* A slab slot that holds no object. */
typedef struct FreeSlot {
    Obj obj;          /* size_class is 0 */
    struct FreeSlot *next;
} FreeSlot;

/* What stands before an object too large for a slab. */
typedef struct LargeObject {
    struct LargeObject *next;
    struct LargeObject *previous;
    size_t size;
    size_t padding;   /* keeps the object at a multiple of 16 bytes */
} LargeObject;

#define OBJ_TYPE(v)        (AS_OBJ(v)->type)
#define IS_STRING(v)       (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_STRING)
#define IS_ARRAY(v)        (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_ARRAY)
#define IS_DICT(v)         (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_DICT)
#define IS_FUNCTION(v)     (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_FUNCTION)
#define IS_CLOSURE(v)      (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_CLOSURE)
#define IS_NATIVE(v)       (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_NATIVE)
#define IS_FFI(v)          (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_FFI)
#define IS_NATIVE_HANDLE(v) (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_NATIVE_HANDLE)
#define IS_STRUCT(v)       (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_STRUCT)
#define IS_INSTANCE(v)     (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_INSTANCE)
/* Not IS_ERROR: <windows.h> defines that name as a status-code test. */
#define IS_ERROR_OBJ(v)    (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_ERROR)
#define IS_VM_TASK(v)      (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_VM_TASK)
#define IS_COROUTINE(v)    (IS_OBJ(v) && OBJ_TYPE(v) == OBJ_COROUTINE)

#define AS_STRING(v)       ((ObjString*)AS_OBJ(v))
#define AS_CSTRING(v)      (((ObjString*)AS_OBJ(v))->chars)
#define AS_ARRAY(v)        ((ObjArray*)AS_OBJ(v))
#define AS_DICT(v)         ((ObjDict*)AS_OBJ(v))
#define AS_FUNCTION(v)     ((ObjFunction*)AS_OBJ(v))
#define AS_CLOSURE(v)      ((ObjClosure*)AS_OBJ(v))
#define AS_NATIVE(v)       ((ObjNative*)AS_OBJ(v))
#define AS_FFI(v)          ((ObjFFI*)AS_OBJ(v))
#define AS_NATIVE_HANDLE(v) ((ObjNativeHandle*)AS_OBJ(v))
#define AS_STRUCT_OBJ(v)   ((ObjStruct*)AS_OBJ(v))
#define AS_INSTANCE(v)     ((ObjInstance*)AS_OBJ(v))
#define AS_ERROR(v)        ((ObjError*)AS_OBJ(v))
#define AS_VM_TASK(v)      ((ObjVMTask*)AS_OBJ(v))
#define AS_COROUTINE(v)    ((ObjCoroutine*)AS_OBJ(v))

/* String */
struct ObjString {
    Obj obj;
    int length;
    int capacity;
    uint32_t hash;    /* 0 until string_hash() computes it */
    bool is_rope;
    bool is_interned; /* in the VM's string table */
    uint16_t global_slot; /* where the globals table last had this name */
    union {
        char *chars;     /* the text of a string that is not a rope */
        ObjString *left; /* a rope's text is that of `left` and then `right` */
    };
    ObjString *right;    /* text that fits is kept from here on instead */
};

/* Array */
struct ObjArray {
    Obj obj;
    int count;
    int capacity;
    Value *items; /* right after the ObjArray at first, when its size is known */
};

/* The most items an array is made with in one allocation. */
#define MAX_INLINE_ITEMS 32

static inline bool array_is_inline(const ObjArray *array) {
    return array->items == (const Value *)(array + 1);
}

/* Dictionary Entry */
typedef struct {
    Value key;         /* any value but null and NaN; DICT_DELETED_KEY once deleted */
    uint32_t hash;     /* dict_key_hash(key), 0 once deleted */
    Value value;
} DictEntry;

/* A deleted dict entry's key: a NaN bit pattern, and NaN is never a key. */
#define DICT_DELETED_KEY ((Value)0x7FF4000000000001ULL)

/* A deleted Table entry's key */
#define TOMBSTONE_KEY ((ObjString *)(uintptr_t)1)

/* Dictionary
 *
 * `entries` holds the keys and values in the order they were added. Entries
 * below entry_count are active, or deleted with the key DICT_DELETED_KEY.
 *
 * A dict with room for up to SMALL_DICT_ENTRIES has no index: a lookup goes
 * through its entries. Its first entries are kept right after the ObjDict, in
 * one allocation. Past that room, entries are in a block of their own.
 *
 * A larger dict has a table of `capacity` slots right after its entries, which
 * is always at least a quarter empty (see dict_index):
 *   0             = empty slot
 *   >0            = the entry at entries[slot - 1]
 *   TOMBSTONE_IDX = deleted slot (a lookup goes on past it)
 *
 * Keys: any value except null and NaN. Numbers are stored by value (a whole
 * number that fits an int as an int, -0 as 0), so two keys are the same key
 * exactly when == says they are equal: 1 and 1.0 match, 1 and "1" do not.
 * Strings match by contents, everything else by identity.
 */
#define TOMBSTONE_IDX (-1)
#define SMALL_DICT_ENTRIES 8

struct ObjDict {
    Obj obj;
    int count;           /* number of active entries */
    int entry_count;     /* number of entries, with the deleted ones */
    int entry_capacity;  /* how many entries there is room for */
    int capacity;        /* size of the index table (a power of 2), 0 without one */
    uint32_t version;
    uint32_t keys_added; /* so a for loop can tell that a key was added */
    /* The entries of the last two text keys that were read or set. Two, as code
       often uses two fields of a dict or a module in turn. They always lie
       within the room for entries, which has at least two. */
    uint16_t recent[2];
    /* An enum's dict: no write may change it, since the compiler turns
       Color.Red into its number. */
    bool read_only;
    DictEntry *entries;
};

static inline bool dict_is_inline(const ObjDict *dict) {
    return dict->entries == (const DictEntry *)(dict + 1);
}

static inline int32_t *dict_index(const ObjDict *dict) {
    return (int32_t *)(dict->entries + dict->entry_capacity);
}

/* The bytes of a dict's own block of entries, 0 when they are inline. */
static inline size_t dict_block_size(const ObjDict *dict) {
    if (dict_is_inline(dict)) return 0;
    return sizeof(DictEntry) * (size_t)dict->entry_capacity +
           sizeof(int32_t) * (size_t)dict->capacity;
}

/* Hash Table (globals, string interning, field index) */
typedef struct {
    ObjString *key;
    uint32_t hash;
    Value value;
} TableEntry;

typedef struct {
    int count;
    int capacity;
    TableEntry *entries;
} Table;

/* ========================================================================
 * Bytecode Chunk
 * ======================================================================== */
typedef uint32_t Instruction;

/* Instruction encoding: 32-bit words with the opcode in the low byte.
 *   ABC   [Op:8][A:8][B:8][C:8]
 *   ABx   [Op:8][A:8][Bx:16]
 *   AsBx  [Op:8][A:8][sBx:16]   sBx stored plus 0x8000 (TESTJMP, TESTERRJMP,
 *                               the FORLOOP family)
 *   sBx   [Op:8][sBx:24]        sBx stored plus 0x7FFFFF (JMP, LOOP)
 * Jump offsets count from the word after the jump. In the opcode list, R[n]
 * is register n, K[n] constant n, and sB and sC are B and C read as int8.
 * "+ JMP" or "+ AUX" means a data word of that kind follows the instruction;
 * AUX.Bx is that word's Bx field. */
#define ENCODE_ABC(op,a,b,c) ((Instruction)(op) | ((Instruction)(a)<<8) | ((Instruction)(b)<<16) | ((Instruction)(c)<<24))
#define ENCODE_ABx(op,a,bx)  ((Instruction)(op) | ((Instruction)(a)<<8) | ((Instruction)(bx)<<16))
#define ENCODE_sBx(op,sbx)   ((Instruction)(op) | ((Instruction)((sbx)+0x7FFFFF)<<8))
#define ENCODE_AsBx(op,a,sbx) ((Instruction)(op) | ((Instruction)(a)<<8) | ((Instruction)((sbx)+0x8000)<<16))

#define GET_OPCODE(inst) ((inst) & 0xFF)
#define GET_A(inst)      (((inst) >> 8) & 0xFF)
#define GET_B(inst)      (((inst) >> 16) & 0xFF)
#define GET_sB(inst)     ((int8_t)GET_B(inst))
#define GET_C(inst)      (((inst) >> 24) & 0xFF)
#define GET_sC(inst)     ((int8_t)GET_C(inst))
#define GET_Bx(inst)     (((inst) >> 16) & 0xFFFF)
#define GET_sBx(inst)    ((int)(((inst) >> 8) & 0xFFFFFF) - 0x7FFFFF)
#define GET_AsBx_A(inst)  (((inst) >> 8) & 0xFF)
#define GET_AsBx_sBx(inst) ((int)(((inst) >> 16) & 0xFFFF) - 0x8000)

/* The types that LEN measures, as bits of its C operand. */
#define MG_LEN_STRING 1
#define MG_LEN_ARRAY  2
#define MG_LEN_DICT   4
#define MG_LEN_ANY    (MG_LEN_STRING | MG_LEN_ARRAY | MG_LEN_DICT)

/* GETFIELD_PROP and ADDLOCAL/SUBLOCAL_FIELD_PROP are followed by a
   TESTERRJMP whose error path is exactly this many instructions, so on
   success the VM skips a fixed distance instead of loading the jump. The
   compiler pads a shorter path and does not fuse where the path is longer;
   the bytecode verifier checks it. */
#define MG_FUSED_ERROR_PATH_WORDS 3

/* Opcode set, in encoding order. Each X(NAME) entry lists its operands.
   The OpCode enum, the disassembler's names and the VM dispatch table are
   all generated from this list, so they always agree. */
#define MG_OPCODES(X) \
    /* Load/Store */                                                                                  \
    X(LOADK)               /* A Bx: R[A] = K[Bx] */                                                   \
    X(LOADBOOL)            /* A B C: R[A] = (B != 0); if C, skip the next instruction */              \
    X(LOADNIL)             /* A: R[A] = null */                                                       \
    X(MOVE)                /* A B: R[A] = R[B] */                                                     \
                                                                                                      \
    /* Globals */                                                                                     \
    X(GETGLOBAL)           /* A Bx: R[A] = globals[K[Bx]]; an error if undefined */                   \
    X(SETGLOBAL)           /* A Bx: globals[K[Bx]] = R[A] */                                          \
                                                                                                      \
    /* Upvalues */                                                                                    \
    X(GETUPVAL)            /* A B: R[A] = upvalues[B] */                                              \
    X(SETUPVAL)            /* A B: upvalues[B] = R[A] */                                              \
                                                                                                      \
    /* Arithmetic (register-register) */                                                              \
    X(ADD)                 /* A B C: R[A] = R[B] + R[C]; two strings are joined */                    \
    X(SUB)                 /* A B C: R[A] = R[B] - R[C] */                                            \
    X(MUL)                 /* A B C: R[A] = R[B] * R[C] */                                            \
    X(DIV)                 /* A B C: R[A] = R[B] / R[C] */                                            \
    X(MOD)                 /* A B C: R[A] = R[B] % R[C] */                                            \
    X(NEG)                 /* A B: R[A] = -R[B] */                                                    \
                                                                                                      \
    /* Arithmetic with a constant or an immediate */                                                  \
    X(ADDK)                /* A B C: R[A] = R[B] + K[C] */                                            \
    X(SUBK)                /* A B C: R[A] = R[B] - K[C] */                                            \
    X(MULK)                /* A B C: R[A] = R[B] * K[C] */                                            \
    X(DIVK)                /* A B C: R[A] = R[B] / K[C] */                                            \
    X(MODK)                /* A B C: R[A] = R[B] % K[C] */                                            \
    X(ADDI)                /* A B sC: R[A] = R[B] + sC */                                             \
    X(SUBI)                /* A B sC: R[A] = R[B] - sC */                                             \
    X(MULI)                /* A B sC: R[A] = R[B] * sC */                                             \
    X(DIVI)                /* A B sC: R[A] = R[B] / sC */                                             \
    X(MODI)                /* A B sC: R[A] = R[B] % sC */                                             \
                                                                                                      \
    /* Comparison */                                                                                  \
    X(EQ)                  /* A B C: R[A] = R[B] == R[C] */                                           \
    X(NEQ)                 /* A B C: R[A] = R[B] != R[C] */                                           \
    X(LT)                  /* A B C: R[A] = R[B] <  R[C] */                                           \
    X(LE)                  /* A B C: R[A] = R[B] <= R[C] */                                           \
    X(EQI)                 /* A B sC: R[A] = R[B] == sC */                                            \
    X(NEQI)                /* A B sC: R[A] = R[B] != sC */                                            \
    X(LTI)                 /* A B sC: R[A] = R[B] <  sC */                                            \
    X(LEI)                 /* A B sC: R[A] = R[B] <= sC */                                            \
    X(GTI)                 /* A B sC: R[A] = R[B] >  sC */                                            \
    X(GEI)                 /* A B sC: R[A] = R[B] >= sC */                                            \
    X(EQI_TEST)            /* A sB + JMP: if R[A] == sB, skip the JMP, else take it */                \
    X(NEQI_TEST)           /* A sB + JMP: if R[A] != sB, skip the JMP, else take it */                \
    X(LTI_TEST)            /* A sB + JMP: if R[A] <  sB, skip the JMP, else take it */                \
    X(LEI_TEST)            /* A sB + JMP: if R[A] <= sB, skip the JMP, else take it */                \
    X(GTI_TEST)            /* A sB + JMP: if R[A] >  sB, skip the JMP, else take it */                \
    X(GEI_TEST)            /* A sB + JMP: if R[A] >= sB, skip the JMP, else take it */                \
    X(MODI_EQI_TEST)       /* A sB sC + JMP: if R[A] % sB == sC, skip the JMP, else take it */        \
    X(MODI_NEQI_TEST)      /* A sB sC + JMP: if R[A] % sB != sC, skip the JMP, else take it */        \
    X(EQ_TEST)             /* A B + JMP: if R[A] == R[B], skip the JMP, else take it */               \
    X(NEQ_TEST)            /* A B + JMP: if R[A] != R[B], skip the JMP, else take it */               \
    X(LT_TEST)             /* A B + JMP: if R[A] <  R[B], skip the JMP, else take it */               \
    X(LE_TEST)             /* A B + JMP: if R[A] <= R[B], skip the JMP, else take it */               \
                                                                                                      \
    /* Logical */                                                                                     \
    X(NOT)                 /* A B: R[A] = not R[B] */                                                 \
    X(TESTSET)             /* A B C + JMP: if truthy(R[B]) == (C != 0), R[A] = R[B] and take the      \
                              JMP, else skip it */                                                    \
    X(TESTJMP)             /* A sBx: if R[A] is false or null, pc += sBx */                           \
    X(TRUEJMP)             /* A sBx: unless R[A] is false or null, pc += sBx */                       \
    X(TESTERRJMP)          /* A sBx: if R[A] is not an error, pc += sBx */                            \
                                                                                                      \
    /* Strings and lengths */                                                                         \
    X(TOSTRING)            /* A B: R[A] = tostring(R[B]) */                                           \
    X(LEN)                 /* A B C: R[A] = len(R[B]); an error unless its type is in MG_LEN C */     \
                                                                                                      \
    /* Jumps and range loops */                                                                       \
    X(JMP)                 /* sBx: pc += sBx; a backward jump checks for interrupts */                \
    X(LOOP)                /* sBx: pc -= sBx; checks for interrupts */                                \
    X(FORPREP)             /* A: range start R[A], end R[A+1]: makes both doubles, R[A] -= 1 */        \
    X(FORLOOP)             /* A sBx: R[A] += 1; if R[A] <  R[A+1], pc += sBx back to the body */       \
    X(FORLOOP_INC)         /* A sBx: R[A] += 1; if R[A] <= R[A+1], pc += sBx (inclusive range) */      \
    X(JMP_FORLOOP)         /* sBx: pc += sBx, to a FORLOOP or FORLOOP_INC, and runs that at once */    \
    X(FORPREP_STEP)        /* A sBx: range R[A]..R[A+1] by step R[A+2], inclusive if R[A+3]:          \
                              check them, set up R[A+3..A+4], pc += sBx past the loop if empty */      \
    X(FORLOOP_STEP)        /* A sBx: R[A] += R[A+2]; while within R[A+1], pc += sBx back to the body */ \
                                                                                                      \
    /* Functions */                                                                                   \
    X(CLOSURE)             /* A Bx + one word per upvalue: R[A] = closure of K[Bx]; a capture word    \
                              is opcode byte 1 with register A, or 0 with enclosing upvalue A */      \
    X(CALL)                /* A B C: R[A..A+C-2] = R[A](R[A+1..A+B]), keeping C-1 results */          \
    X(CALLG)               /* A B C: R[A] = globals[K[C]](R[A+1..A+B]), one result */                 \
    X(MCALL)               /* A B C: CALL whose receiver R[A+1] is dropped from the arguments         \
                              unless it is an instance or native handle */                            \
    X(CALLR)               /* A B C: R[A] = R[B](R[A+1..A+C]), one result */                          \
    X(CALLSELF)            /* A B C: CALL of the running closure */                                   \
                                                                                                      \
    /* Updates in place */                                                                            \
    X(ADDUP)               /* A B: upvalues[A] = upvalues[A] + R[B] */                                \
    X(ADDLOCAL)            /* A B: R[A] = R[A] + R[B] */                                              \
    X(SUBLOCAL)            /* A B: R[A] = R[A] - R[B] */                                              \
    X(ADDLOCAL_FIELD_PROP) /* A B C + TESTERRJMP: R[A] += R[B].K[C]?, then skip the TESTERRJMP and    \
                              its MG_FUSED_ERROR_PATH_WORDS-instruction error path; when the key or   \
                              field is missing, put the error in its register and run it */           \
    X(SUBLOCAL_FIELD_PROP) /* A B C + TESTERRJMP: R[A] -= R[B].K[C]?, like ADDLOCAL_FIELD_PROP */     \
    X(ADDLOCAL_LEN)        /* A B: R[A] += len(R[B]) */                                               \
    X(SUBLOCAL_LEN)        /* A B: R[A] -= len(R[B]) */                                               \
    X(ADDLOCAL_MULI)       /* A B sC: R[A] += R[B] * sC */                                            \
    X(SUBLOCAL_MULI)       /* A B sC: R[A] -= R[B] * sC */                                            \
    X(ADDLOCAL_MULK)       /* A B C: R[A] += R[B] * K[C] */                                           \
    X(SUBLOCAL_MULK)       /* A B C: R[A] -= R[B] * K[C] */                                           \
    X(ADDLOCAL_DIVI)       /* A B sC: R[A] += R[B] / sC */                                            \
    X(SUBLOCAL_DIVI)       /* A B sC: R[A] -= R[B] / sC */                                            \
    X(ADDLOCAL_MODI)       /* A B sC: R[A] += R[B] % sC */                                            \
    X(SUBLOCAL_MODI)       /* A B sC: R[A] -= R[B] % sC */                                            \
    X(RETURN)              /* A B: return R[A..A+B-1]; B = 0 returns null, using R[A] */              \
                                                                                                      \
    /* Arrays, indexing and dicts */                                                                  \
    X(NEWARRAY)            /* A B C: R[A] = [R[B], ..., R[B+C-1]]; C = 0: [] with room for B items */ \
    X(ARRAY_PUSH)          /* A B: push R[B] onto the array R[A] */                                   \
    X(GETINDEX)            /* A B C: R[A] = R[B][R[C]] */                                             \
    X(GETINDEX_TRY)        /* A B C: R[A], R[A+1] = R[B][R[C]], null; or null, err if the item is     \
                              missing */                                                              \
    X(SETINDEX)            /* A B C: R[A][R[B]] = R[C] */                                             \
    X(NEWDICT)             /* A B: R[A] = &< > with room for B entries */                             \
                                                                                                      \
    /* Fields of structs, dicts, errors and native handles */                                         \
    X(GETFIELD)            /* A B C: R[A] = R[B].K[C]; null when missing */                           \
    X(GETFIELD_TRY)        /* A B C: R[A], R[A+1] = R[B].K[C], null; or null, err when missing */     \
    X(GETFIELD_PROP)       /* A B C + TESTERRJMP: R[A] = R[B].K[C] (the ? operator), then skip the    \
                              TESTERRJMP and its error path, like ADDLOCAL_FIELD_PROP; when missing,  \
                              R[A] = null, put the error in its register and run it */                \
    X(SETFIELD)            /* A B C: R[A].K[B] = R[C] */                                              \
    X(UPDATEFIELD)         /* A B C + ADD, SUB, ADDI or SUBI + SETFIELD: GETFIELD for an update of    \
                              that field; with two doubles it does the next two as well, and skips    \
                              them */                                                                 \
    X(GETFIELD_IDX)        /* A B C + AUX: R[A] = R[B].fields[C] if field C is named K[AUX.Bx],       \
                              else GETFIELD by that name */                                           \
    X(SETFIELD_IDX)        /* A B C + AUX: R[A].fields[C] = R[B] if field C is named K[AUX.Bx],       \
                              else SETFIELD by that name */                                           \
    X(UPDATEFIELD_IDX)     /* A B C + AUX + ADD, SUB, ADDI or SUBI + SETFIELD_IDX: UPDATEFIELD for    \
                              GETFIELD_IDX */                                                         \
                                                                                                      \
    /* Fused three-operand arithmetic */                                                              \
    X(ADDSUB)              /* A B C + AUX: R[A] = R[B] + R[C] - R[AUX.Bx] */                          \
    X(SUBADD)              /* A B C + AUX: R[A] = R[B] - R[C] + R[AUX.Bx] */                          \
    X(MULADD)              /* A B C + AUX: R[A] = R[B] * R[C] + R[AUX.Bx] */                          \
    X(MULSUB)              /* A B C + AUX: R[A] = R[B] * R[C] - R[AUX.Bx] */                          \
                                                                                                      \
    /* Fused sum tests */                                                                             \
    X(ADD_GT_TEST)         /* A B sC + JMP: if R[A] + R[B] >  sC, skip the JMP, else take it */       \
    X(ADD_GE_TEST)         /* A B sC + JMP: if R[A] + R[B] >= sC, skip the JMP, else take it */       \
    X(SUB_GT_TEST)         /* A B sC + JMP: if R[A] - R[B] >  sC, skip the JMP, else take it */       \
    X(SUB_GE_TEST)         /* A B sC + JMP: if R[A] - R[B] >= sC, skip the JMP, else take it */       \
                                                                                                      \
    /* Iterators */                                                                                   \
    X(ITER_PREP)           /* A B: R[A] = 0, the position in the iterable R[B] (which is R[A-1]) */   \
    X(ITER_NEXT)           /* A B C + JMP: put the item of R[B-1] at position R[B] in R[A], or        \
                              with C = 1 its index in R[A] and the item in R[A+1] (a dict entry       \
                              always goes in R[A] and R[A+1]), advance R[B] and skip the JMP;         \
                              take it when none is left */                                            \
                                                                                                      \
    /* Misc */                                                                                        \
    X(AUX)                 /* data word of the instruction before it, never run on its own */         \
    X(CLOSE_UPVAL)         /* A: close the upvalues that point at R[A] or above */                    \
    X(NEWSTRUCT)           /* A Bx + count + one word per field: R[A] = struct named K[Bx]; the       \
                              field count is in its word's opcode byte, each field name's constant    \
                              index in its word's Bx */                                               \
    X(MCALLFIELD)          /* A B C: R[A] = method K[C] of R[A+1], called with R[A+1..A+B]; R[A+1]    \
                              is dropped unless it is an instance or native handle */                 \
    X(MCALLFIELD0)         /* A B C: MCALLFIELD that keeps no result */                               \
                                                                                                      \
    /* Fused increment and back edge */                                                               \
    X(ADDI_LOOP)           /* A sB C: R[A] += sB; pc -= C; checks for interrupts */                   \
                                                                                                      \
    /* Fields named by a constant past index 255 */                                                   \
    X(GETFIELD_W)          /* A B + AUX: R[A] = R[B].K[AUX.Bx] */                                     \
    X(SETFIELD_W)          /* A B + AUX: R[A].K[AUX.Bx] = R[B] */                                     \
                                                                                                      \
    /* Enum declarations */                                                                           \
    X(SEALDICT)            /* A: makes the dict in R[A] read-only, once its members are set */        \

typedef enum {
#define MG_OPCODE_ENUM(name) OP_##name,
    MG_OPCODES(MG_OPCODE_ENUM)
#undef MG_OPCODE_ENUM
    OP_COUNT        /* number of opcodes, not an instruction */
} OpCode;

/* ========================================================================
 * Bytecode Chunk (holds instructions + constants + debug info)
 * ======================================================================== */
typedef struct {
    int count;
    int capacity;
    Instruction *code;
    int *lines;          /* line number per instruction for errors */
    /* Where in its line each instruction came from, for errors: the 1-based
       byte column in the low 16 bits and the length of the source text it
       marks in the next 15, or 0 when unknown. */
    int *columns;

    int const_count;
    int const_capacity;
    Value *constants;
} Chunk;

MG_API void chunk_init(Chunk *chunk);
MG_API void chunk_free(Chunk *chunk);
MG_API void chunk_write(Chunk *chunk, Instruction inst, int line);
MG_API int chunk_add_constant(Chunk *chunk, Value value);

/* ========================================================================
 * Function Object (compiled bytecode + metadata)
 * ======================================================================== */
struct ObjFunction {
    Obj obj;
    int arity;           /* number of parameters */
    int upvalue_count;
    int reg_count;       /* actual number of registers used (for stack sizing) */
    Chunk chunk;
    ObjString *name;     /* NULL for top-level script */
    ObjString *source_name;
};

/* ========================================================================
 * Closure (function + captured upvalues)
 * ======================================================================== */
struct ObjUpvalue {
    Obj obj;
    Value *location;     /* pointer to the variable (on stack or closed) */
    Value closed;        /* the value once closed; until then the coroutine
                            whose variable this is, or null */
    ObjUpvalue *next;    /* linked list for open upvalues */
};

struct ObjClosure {
    Obj obj;
    ObjFunction *function;
    int upvalue_count;
    ObjUpvalue *upvalues[];  /* flexible array member: eliminates 1 malloc per closure */
};

typedef struct {
    ObjClosure *closure;
    Instruction *ip;         /* instruction pointer */
    Value *slots;            /* pointer into register window */
    int expected_returns;    /* how many return values the caller expects, or
                                BOTTOM_FRAME; they go to `slots` and up */
    int caller_stack_top;    /* active stack high-water mark before this call */
} CallFrame;

/* expected_returns of the first frame of a run or a coroutine, whose return
   ends it. */
#define BOTTOM_FRAME (-1)

typedef struct SavedVMContext {
    Value *stack;
    int stack_capacity;
    int stack_size;
    int stack_top;
    CallFrame *frames;
    int frame_count;
    int frame_capacity;
    ObjUpvalue *open_upvalues;
    ObjCoroutine *current_coroutine;
    bool yield_requested;
    Value yield_values[256];
    int yield_count;
    Value native_return_values[256];
    int native_return_count;
    struct SavedVMContext *next;
} SavedVMContext;

/* ========================================================================
 * Native Function
 * ======================================================================== */
typedef Value (*NativeFn)(VM *vm, int arg_count, Value *args);
typedef void (*NativeHandleFinalizer)(void *data);

struct ObjNative {
    Obj obj;
    NativeFn function;
    ObjString *name;
    int arity;           /* -1 = variadic */
    bool copy_args;      /* host callbacks receive stable, GC-visible arguments */
    bool switches;       /* coroutine.resume and yield: the dispatch loop can do
                            their work itself */
    void *userdata;      /* opaque pointer for FFI trampolines */
    void (*userdata_finalizer)(void *);  /* called when GC frees this ObjNative */
};

/* ========================================================================
 * FFI Native Function
 * ======================================================================== */
struct ObjFFI {
    Obj obj;
    void *c_function;
    ObjString *name;
    int arity;
};

struct ObjNativeHandle {
    Obj obj;
    void *data;
    ObjString *type_name;
    ObjDict *methods;
    NativeHandleFinalizer finalizer;
};

/* ========================================================================
 * Struct Definition & Instance
 * ======================================================================== */
struct ObjStruct {
    Obj obj;
    ObjString *name;
    ObjDict *methods;
    ObjString **field_names;
    int field_count;
    Table field_index;
};

struct ObjInstance {
    Obj obj;
    ObjStruct *klass;
    Value fields[];             /* flexible array member: eliminates separate malloc */
};

/* Structured recoverable error value */
struct ObjError {
    Obj obj;
    ObjString *kind;
    ObjString *message;
    ObjString *file;
    ObjString *function;
    ObjString *hint;
    int line;
};

typedef enum {
    VM_TASK_RUNNING,
    VM_TASK_DONE
} VMTaskState;

struct ObjVMTask {
    Obj obj;
    char *path;
    VMTaskState state;
    int result;
    bool started;
    bool joined;
    atomic_bool cancel_requested;
    VM *child_vm;
    /* Heap strings describing a failure, set when the task finishes; NULL
       when unset. Guarded by `lock`. */
    char *error_kind;
    char *error_message;
    char *error_hint;
#ifdef _WIN32
    void *thread;
    void *lock;
#else
    pthread_t thread;
    pthread_mutex_t lock;
#endif
    /* The spawning VM's module search directories, copied for the child. */
    char **module_paths;
    int module_path_count;
    int timeout_ms;               /* vm.spawn deadline for the child; -1 for none */
    size_t memory_limit;          /* the spawning VM's memory limit; 0 for none */
};

typedef enum {
    COROUTINE_NEW,
    COROUTINE_RUNNING,
    COROUTINE_SUSPENDED,
    COROUTINE_DEAD
} CoroutineState;

struct ObjCoroutine {
    Obj obj;
    ObjClosure *closure;
    CoroutineState state;
    Value *stack;
    int stack_size;
    int stack_capacity;
    int stack_top;
    CallFrame *frames;   /* the calls it was in when it yielded */
    int frame_count;
    int frame_capacity;
    ObjUpvalue *open_upvalues;
};

/* ========================================================================
 * Abstract Syntax Tree
 * ======================================================================== */
typedef enum {
    /* Literals */
    NODE_NUMBER,
    NODE_STRING,
    NODE_INTERP_STRING,
    NODE_BOOL,
    NODE_NULL,
    NODE_IDENTIFIER,

    /* Expressions */
    NODE_UNARY,
    NODE_BINARY,
    NODE_LOGICAL,
    NODE_ASSIGN,
    NODE_CALL,
    NODE_INDEX,
    NODE_TRY,
    NODE_FIELD_GET,
    NODE_FIELD_SET,
    NODE_ARRAY_LITERAL,
    NODE_DICT_LITERAL,
    NODE_STRUCT_LITERAL,
    NODE_VALUE_LIST,
    NODE_MULTI_ASSIGN,
    NODE_REGISTER,

    /* Statements */
    NODE_EXPRESSION_STMT,
    NODE_LET,
    NODE_CONST,
    NODE_BLOCK,
    NODE_IF,
    NODE_LOOP,
    NODE_FOR_RANGE,
    NODE_FOR_IN,
    NODE_BREAK,
    NODE_CONTINUE,
    NODE_RETURN,
    NODE_TRY_BLOCK,
    NODE_TRY_CATCH,
    NODE_DEFER,
    NODE_FN_DECL,
    NODE_STRUCT_DECL,
    NODE_ENUM_DECL,

    /* Modules */
    NODE_IMPORT,
    NODE_EXPORT,

    /* Declarations for the static checker; they emit no bytecode */
    NODE_DIRECTIVE,
    NODE_TYPE_ALIAS,
    NODE_EXTERN_DECL
} NodeType;

/* AST Node */
typedef struct ASTNode ASTNode;
typedef struct MgTypeRef MgTypeRef;

typedef enum {
    MG_TYPE_NAME,
    MG_TYPE_ARRAY,
    MG_TYPE_DICT,
    MG_TYPE_FUNCTION,
    MG_TYPE_SHAPE,
    MG_TYPE_OPTIONAL
} MgTypeKind;

typedef enum {
    MG_DIRECTIVE_STRICT,
    MG_DIRECTIVE_NOCHECK
} MgDirectiveKind;

/* Array of AST node pointers used for block bodies, argument lists, etc */
typedef struct {
    ASTNode **nodes;
    int count;
    int capacity;
} NodeList;

/* Key-value pair for dict/struct literals */
typedef struct {
    ASTNode *key;
    ASTNode *value;
} KVPair;

typedef struct {
    KVPair *pairs;
    int count;
    int capacity;
} KVList;

typedef struct {
    Token name;
    MgTypeRef *type;
} MgTypeField;

struct MgTypeRef {
    MgTypeKind kind;
    int line;
    union {
        /* `module` is the import in geo.Point, or empty. */
        struct { Token name; Token module; } name;
        struct { MgTypeRef *element; } array;
        struct { MgTypeRef *element; } optional;
        struct { MgTypeRef *key; MgTypeRef *value; } dict;
        struct {
            MgTypeRef **params;
            int param_count;
            MgTypeRef *return_type;
        } function;
        struct {
            MgTypeField *fields;
            int field_count;
            int field_capacity;
        } shape;
    } as;
};

/* Parameter definition */
typedef struct {
    Token name;
    MgTypeRef *type;
} Param;

struct ASTNode {
    NodeType type;
    int line;
    /* The source text an error about this node points at, such as the
       operator of a binary expression or the name of a variable; NULL when
       the node has no place in the source. */
    const char *start;
    int length;

    union {
        /* NODE_NUMBER */
        struct { double value; } number;

        /* NODE_STRING, NODE_INTERP_STRING */
        struct { char *value; int length; } string;

        /* NODE_BOOL */
        struct { bool value; } boolean;

        /* NODE_IDENTIFIER */
        struct { Token name; bool is_global; } identifier;

        /* NODE_UNARY: op <operand> */
        struct { MgTokenType op; ASTNode *operand; } unary;

        /* NODE_BINARY: <left> op <right> */
        struct { MgTokenType op; ASTNode *left; ASTNode *right; } binary;

        /* NODE_LOGICAL: <left> (and|or) <right> */
        struct { MgTokenType op; ASTNode *left; ASTNode *right; } logical;

        /* NODE_ASSIGN: <target> = <value> */
        struct { ASTNode *target; ASTNode *value; } assign;

        /* NODE_CALL: <callee>(args...) */
        struct { ASTNode *callee; NodeList args; } call;

        /* NODE_INDEX: <object>[<index>], or the dict lookup <object><<key>> */
        /* field_syntax: written d.name?, which the parser turns into
           d["name"]? so the type checker checks it as a field. */
        struct { ASTNode *object; ASTNode *index; bool field_syntax; } index_expr;

        /* NODE_TRY: <expr>? */
        struct { ASTNode *expr; } try_expr;

        /* NODE_FIELD_GET: <object>.<name> */
        struct { ASTNode *object; Token name; } field_get;

        /* NODE_FIELD_SET: <object>.<name> = <value> */
        struct { ASTNode *object; Token name; ASTNode *value; } field_set;

        /* NODE_ARRAY_LITERAL: [items...] */
        struct { NodeList items; } array_literal;

        /* NODE_DICT_LITERAL: &< key = val, ... > */
        struct { KVList entries; } dict_literal;

        /* NODE_STRUCT_LITERAL: Name { field = val, ... } */
        struct { Token name; KVList fields; } struct_literal;

        /* NODE_EXPRESSION_STMT */
        struct { ASTNode *expr; } expr_stmt;

        /* NODE_LET / NODE_CONST */
        struct {
            Token name;          /* first (or only) variable name */
            Token *extra_names;  /* additional names for multi-return: let a, b = f() */
            MgTypeRef *type_annotation;
            MgTypeRef **extra_type_annotations;
            int name_count;      /* total count (1 = single, >1 = multi) */
            bool is_global;      /* has @ prefix */
            bool is_const;
            ASTNode *initializer;   /* NULL if no = */
        } var_decl;

        /* NODE_BLOCK */
        struct { NodeList stmts; } block;

        /* NODE_IF: if <cond> then <body> [elseif...] [else <else_body>] end */
        struct {
            ASTNode *condition;
            ASTNode *then_branch;
            ASTNode *else_branch;    /* NULL or another NODE_IF (elseif) or NODE_BLOCK */
        } if_stmt;

        /* NODE_LOOP: loop <body> end, or while <condition> <body> end with a
           condition (NULL for loop) */
        struct { ASTNode *condition; ASTNode *body; } loop_stmt;

        /* NODE_FOR_RANGE: for <var> in <start>..<end> [step <step>] <body> end */
        struct {
            Token var;
            ASTNode *start;
            ASTNode *end;
            ASTNode *step;          /* NULL for a step of 1 */
            bool inclusive;         /* ..= vs .. */
            ASTNode *body;
        } for_range;

        /* NODE_FOR_IN: for <var> [, <var2>] in <iterable> <body> end */
        struct {
            Token var;
            Token var2;             /* second var for dicts (key,value) */
            bool has_var2;
            ASTNode *iterable;
            ASTNode *body;
        } for_in;

        /* NODE_RETURN: return [values...] */
        struct { NodeList values; } return_stmt;

        /* NODE_TRY_BLOCK: try <body> end, as an expression */
        struct { ASTNode *body; } try_block;

        /* NODE_TRY_CATCH: try <body> catch <name> <catch_body> end */
        struct { ASTNode *body; Token err_name; ASTNode *catch_body; } try_catch;

        /* NODE_DEFER: defer <expr> */
        struct { ASTNode *call; } defer_stmt;

        /* NODE_FN_DECL, also used for function literals (empty name) */
        struct {
            Token name;
            Token method_struct;   /* if this is StructName.method */
            bool is_method;
            Param *params;
            int param_count;
            MgTypeRef *return_type;
            ASTNode *body;
        } fn_decl;

        /* NODE_STRUCT_DECL */
        struct {
            Token name;
            Param *fields;
            int field_count;
        } struct_decl;

        /* NODE_ENUM_DECL: enum Name { A, B, ... } */
        struct {
            Token name;
            Token *variants;
            int variant_count;
        } enum_decl;

        /* NODE_IMPORT: import "path" [as alias] */
        struct {
            Token path;
            Token alias;
            bool has_alias;
        } import_stmt;

        /* NODE_EXPORT: export <declaration> */
        struct { ASTNode *declaration; } export_stmt;

        /* NODE_DIRECTIVE: !strict or !nocheck */
        struct { MgDirectiveKind kind; Token name; } directive;

        /* NODE_TYPE_ALIAS: type Name = <type> */
        struct { Token name; MgTypeRef *type; } type_alias;

        /* NODE_VALUE_LIST: the values of let a, b = 1, 2 or a, b = 1, 2, one
           for each name or target */
        struct { NodeList items; } value_list;

        /* NODE_MULTI_ASSIGN: a, b = <values>, where <values> is one
           expression or a NODE_VALUE_LIST */
        struct { NodeList targets; ASTNode *values; } multi_assign;

        /* NODE_REGISTER: a value the compiler already holds in register
           `reg`; made only by the compiler, never by the parser */
        struct { int reg; } reg_ref;

        /* NODE_EXTERN_DECL: extern fn name(params): type, or extern const name: type */
        struct {
            bool is_function;
            Token name;
            Param *params;
            int param_count;
            MgTypeRef *type;
        } extern_decl;

    } as;
};

/* AST allocation / helpers */
/* Code can be nested this many levels deep: blocks, functions, brackets and
   unary operators each count one. The parser and the compiler recurse once
   per level, so the limit keeps source text from overflowing the C stack. */
#define MG_MAX_NESTING 200
/* A chain such as a + b + c or a.b.c makes the tree one level deeper per
   link without nesting. Each link takes a register, and a function has 256,
   so valid code stays well below this. */
#define MG_MAX_TREE_DEPTH 500

MG_API ASTNode *ast_alloc(NodeType type, int line);
MG_API void ast_free(ASTNode *node);
/* Replaces an operation on two number or two string literals by its result.
   Returns `node`. */
ASTNode *ast_fold_literals(ASTNode *node);
MG_API MgTypeRef *type_ref_alloc(MgTypeKind kind, int line);
MG_API void type_ref_free(MgTypeRef *type);
MG_API void node_list_init(NodeList *list);
MG_API void node_list_write(NodeList *list, ASTNode *node);
MG_API void node_list_free(NodeList *list);
MG_API void kv_list_init(KVList *list);
MG_API void kv_list_write(KVList *list, ASTNode *key, ASTNode *value);
MG_API void kv_list_free(KVList *list);

/* ========================================================================
 * Hash Table API (defined above)
 * ======================================================================== */

MG_API void table_init(Table *table);
MG_API void table_free(Table *table);
MG_API bool table_get(Table *table, ObjString *key, Value *value);
MG_API bool table_set(Table *table, ObjString *key, Value value);
MG_API bool table_delete(Table *table, ObjString *key);
TableEntry *table_find_global(Table *globals, ObjString *name);
MG_API ObjString *table_find_string(Table *table, const char *chars, int length,
                                    uint32_t hash);

/* ========================================================================
 * Virtual Machine
 * ======================================================================== */
#define FIELD_IC_SIZE 128   /* must be power of 2 */
typedef struct {
    ObjStruct *klass;
    ObjString *name;
    int index;
} FieldICEntry;

#define METHOD_IC_SIZE 128  /* must be power of 2 */
typedef struct {
    ObjStruct *klass;
    ObjString *name;
    Value method;
} MethodICEntry;


struct VMRoot {
    Value value;
    VMRoot *next;
};

struct NativeArgRoot {
    Value *values;
    int count;
    NativeArgRoot *previous;
};

struct VM {
    /* Call stack */
    CallFrame *frames;           /* grows up to MAX_CALL_FRAMES */
    int frame_capacity;
    int frame_count;

    /* Register file / value stack */
    Value *stack;
    int stack_size;
    int stack_capacity;
    int stack_top;       /* highest stack index in active use (for GC scanning) */

    /* Globals */
    Table globals;
    FieldICEntry field_ic[FIELD_IC_SIZE];     /* inline cache for struct fields */
    MethodICEntry method_ic[METHOD_IC_SIZE];  /* inline cache for struct methods */

    /* String interning */
    Table strings;

    /* Open upvalues (linked list) */
    ObjUpvalue *open_upvalues;

    /* Values retained explicitly by host-language bindings. */
    VMRoot *host_roots;

    /* The coroutine that is running, or NULL in code outside one. */
    ObjCoroutine *current_coroutine;
    bool yield_requested;
    Value yield_values[256];
    int yield_count;
    Value native_return_values[256];
    int native_return_count;
    SavedVMContext *saved_contexts;
    struct ContextSlot *free_contexts;  /* contexts ready for reuse (vm.c) */
    int coroutine_depth;          /* coroutines resumed inside each other */
    atomic_bool cancel_requested;
    uint64_t deadline_ms;         /* monotonic ms; 0 means no deadline */
    int32_t interrupt_counter;    /* calls and back edges left before the next check */
    int32_t interrupt_period;     /* length of the countdown interrupt_counter is in */
    uint64_t ticks;               /* calls and back edges counted at the checks */
    MgHook hook;                  /* vm_set_hook */
    void *hook_userdata;
    uint32_t hook_interval;
    uint32_t hook_remaining;      /* ticks left before the hook runs */
    bool hook_running;            /* the hook is not called while it runs */
    uint64_t random_state[4];     /* xoshiro256** state of math.random */

    /* Upvalue cache: direct-mapped by stack slot offset for O(1) capture */
    ObjUpvalue **upvalue_cache;
    int upvalue_cache_capacity;

    /* Closures queued by task.run(). vm_run_function runs them in order,
       each to completion, after the script itself finishes. */
    struct {
        ObjClosure **items;
        int count;
        int capacity;
    } task_queue;

    /* Isolated VMs started by vm.spawn(). Running native threads keep their
       handles rooted here so GC cannot free a task object still owned by a
       worker thread. Completed tasks are untracked by join/try_join. */
    struct {
        ObjVMTask **items;
        int count;
        int capacity;
    } vm_tasks;

    /* Host directories searched by import and vm.spawn after the importing
       script's own directory and before the working directory. */
    char **module_paths;
    int module_path_count;
    int module_path_capacity;

    /* Host module resolver (vm_set_module_resolver), and the module it
       handed over with vm_provide_module during its current call. */
    MgModuleResolver module_resolver;
    void *module_resolver_userdata;
    char *provided_module_name;
    char *provided_module_source;

    /* Integer-to-string cache: maps small non-negative integers to interned ObjString* */
    ObjString **int_str_cache;
    uint32_t *int_str_cache_used;
    int int_str_cache_used_count;

    /* Slab allocator: free lists and backing slabs for small objects */
    FreeSlot *slab_free_lists[SLAB_CLASS_COUNT];
    Slab *slab_blocks;
    LargeObject *large_objects;

    /* GC state */
    Obj **young;              /* the objects made since the last collection */
    int young_count;
    int young_capacity;
    /* Which of them C code may still hold without having rooted them (see
       protect_unrooted in gc.c): those a host made before the run, from
       host_from to host_to, and those from native_from on, made since a
       native function was called, if one is running. */
    int host_from;
    int host_to;
    int native_from;
    size_t bytes_allocated;
    size_t peak_bytes_allocated;  /* highest bytes_allocated seen at a collection */
    size_t young_bytes;       /* bytes in young generation only */
    size_t next_gc;
    size_t nursery_limit;     /* young_bytes that start a minor collection */
    size_t nursery_max;       /* GC_NURSERY_BYTES, or less with a memory limit */
    bool minor_gc_active;     /* minor tracing ignores old-to-old edges */

    /* Remembered set: old-gen objects that reference young-gen objects */
    Obj **remembered_set;
    int remembered_count;
    int remembered_capacity;
    /* Slots of large old arrays and dicts that were given a young value. */
    RememberedSlot *remembered_slots;
    int remembered_slot_count;
    int remembered_slot_capacity;

    /* GC gray stack for tri-color marking */
    Obj **gray_stack;
    int gray_count;
    int gray_capacity;

    /* The last runtime error. The texts are heap strings of any length, or
       a shared empty string when unset, so they are never NULL. */
    char *last_error_message;
    char last_error_kind[32];
    char *last_error_trace;
    char *last_error_file;
    char *last_error_function;
    char *last_error_hint;
    int last_error_line;
    int last_error_column;
    int last_error_length;       /* bytes of source the error marks at the column */
    /* The errors of the last compile that failed (see vm_compile_error). */
    MgDiagnostic *compile_errors;
    int compile_error_count;
    bool suppress_error_output;  /* capture diagnostics without writing to stderr */
    bool color_errors;           /* print errors with ANSI colors (the CLI on a console) */
    bool collect_returns;        /* keep the bottom frame's results for vm_call */
    int host_call_depth;         /* vm_call calls made inside a running script */
    bool sandboxed;              /* see vm_set_sandbox */

    /* See vm_set_memory_limit. Where memory grows but no collection can run,
       crossing the limit only sets memory_limit_crossed, and the next safe
       point (an allocation, or the interrupt check) collects and decides.
       memory_limit_reported stays set from the MemoryError until the error
       is cleared, so the VM stops without collecting again. */
    size_t memory_limit;
    bool memory_limit_crossed;
    bool memory_limit_reported;
    ObjNative *calling_native;  /* the native function that is running, or NULL */

    /* Stable argument snapshots for currently executing host callbacks. */
    NativeArgRoot *native_arg_roots;
};

typedef enum {
    INTERPRET_OK,
    INTERPRET_COMPILE_ERROR,
    INTERPRET_RUNTIME_ERROR,
    INTERPRET_YIELD
} InterpretResult;

MG_API void vm_init(VM *vm);
MG_API void vm_free(VM *vm);
MG_API VM *vm_new(void);
MG_API void vm_delete(VM *vm);
MG_API void vm_register_native(VM *vm, const char *name, NativeFn function,
                               int arity, void *userdata,
                               void (*userdata_finalizer)(void *));
MG_API ObjFFI *vm_register_ffi(VM *vm, const char *name, void *c_func, int arity);
MG_API ObjNativeHandle *vm_new_native_handle(
    VM *vm, const char *type_name, void *data, NativeHandleFinalizer finalizer);
MG_API bool vm_native_handle_set_method(
    VM *vm, ObjNativeHandle *handle, const char *name, NativeFn function,
    int arity, void *userdata, void (*userdata_finalizer)(void *));
MG_API void *vm_native_handle_data(Value value, const char *type_name);
MG_API Value vm_native_handle_value(ObjNativeHandle *handle);
MG_API bool vm_set_global_value(VM *vm, const char *name, Value value);
MG_API bool vm_get_global_value(VM *vm, const char *name, Value *out);
MG_API InterpretResult vm_interpret(VM *vm, const char *source);
MG_API InterpretResult vm_interpret_named(VM *vm, const char *source,
                                          const char *name);
MG_API InterpretResult vm_run_function(VM *vm, ObjFunction *function);
/* Calls `callable`, a Magnesium function or a native function, with `argc`
   arguments, and returns its results. It works between runs and from inside
   a native function while a script runs (up to MG_MAX_HOST_CALL_DEPTH calls
   deep), under the same deadline, cancellation and memory limit as the
   script.
   On INTERPRET_OK, *result_count (when not NULL) is the number of values
   the call returned, and the first `max_results` of them are written to
   `results`. A native that fails returns null and its error, as two
   results, like a Magnesium function that returns `null, err`. The results
   are not rooted: root any that must survive later allocation.
   On INTERPRET_RUNTIME_ERROR, vm_last_error and the other vm_last_error_*
   functions describe the failure. A native function that called vm_call and
   wants to go on after a failure must call vm_clear_error first, since the
   VM stops a script when a native returns with an error set. */
#define MG_MAX_HOST_CALL_DEPTH 32
/* A coroutine can resume another one, which can resume another, this deep.
   Most resumes stay in the running dispatch loop. One from C code, or through
   a local variable that holds coroutine.resume, runs the loop again on the C
   stack. */
#define MG_MAX_COROUTINE_DEPTH 100
MG_API InterpretResult vm_call(VM *vm, Value callable, int argc, const Value *args,
                               Value *results, int max_results, int *result_count);
/* Resumes a coroutine (made with coroutine.create) until it yields, returns
   or fails, as coroutine.resume does, so a host can drive one step at a time,
   for example once per frame. Returns INTERPRET_YIELD with the yielded values,
   INTERPRET_OK with the returned values once the coroutine has finished, or
   INTERPRET_RUNTIME_ERROR. Results work as in vm_call. Resuming a finished or
   running coroutine, or a value that is not a coroutine, fails with the kind
   "StateError" or "TypeError". */
MG_API InterpretResult vm_resume(VM *vm, Value coroutine, Value *results,
                                 int max_results, int *result_count);
/* Ticks measure the work a VM does: one for each function call and each loop
   iteration. The count depends only on the script, its input and the runtime
   version, never on the machine, so a limit in ticks stops a script at the
   same point everywhere. vm_ticks returns the VM's count so far.
   vm_set_hook makes the VM call `hook` every `interval` ticks (at least 1)
   with the running function, file, line and call depth, for example to
   enforce a tick budget, to sample where time goes, or to watch a script.
   Hooks run at calls and loop iterations, not on every line. While the hook
   runs it is not called again; it may read values and use vm_call. Returning
   false stops the script: with the error the hook raised with
   vm_raise_error, or else a "HookError". A hook set while a script runs
   first fires within 1,024 ticks. NULL removes it. */
MG_API void vm_set_hook(VM *vm, MgHook hook, uint32_t interval, void *userdata);
MG_API uint64_t vm_ticks(VM *vm);
/* Raises a runtime error with an error kind, as vm_runtime_error does with
   "RuntimeError": the running script stops when control returns to it. */
MG_API void vm_raise_error(VM *vm, const char *kind, const char *message);
/* Compile without running. On failure they return NULL, print the errors
   to stderr (unless the VM was told not to) and keep them for
   vm_compile_error; vm_last_error then holds the first one, with the kind
   "CompileError". */
MG_API ObjFunction *vm_compile(VM *vm, const char *source);
MG_API ObjFunction *vm_compile_named(VM *vm, const char *source,
                                     const char *name);

/* One error of the last compile that failed. Lines and columns are 1-based,
   columns and lengths count bytes, and 0 means unknown. The texts are ""
   when absent, and stay valid until the next compile or vm_clear_error. */
typedef struct {
    const char *file;
    int line;
    int column;
    int length;
    const char *message;
    const char *label;   /* short text for the marked code */
    const char *hint;    /* how to fix it */
    /* A second place that explains the error, such as where an unclosed
       bracket opened; related_line is 0 when there is none. */
    const char *related_file;
    int related_line;
    int related_column;
    int related_length;
    const char *related_label;
} MgCompileError;

/* The number of errors the last failed compile reported (0 after a compile
   that worked), and error `index` of them. Returns false when `index` is out
   of range. */
MG_API int vm_compile_error_count(VM *vm);
MG_API bool vm_compile_error(VM *vm, int index, MgCompileError *out);

/* Module search directories. A relative import or vm.spawn path is looked up
   in the importing script's directory, then in these directories in the
   order they were added, then in the working directory. Returns false if
   the directory is empty or memory runs out. */
MG_API bool vm_add_module_path(VM *vm, const char *directory);
MG_API void vm_clear_module_paths(VM *vm);
/* Host module resolver. Imports are compiled when the importing code is
   compiled, and the resolver is asked first for each one, in sandbox mode
   too. It receives the importing file's name (as given to vm_compile_named;
   for a module it provided, its canonical name) and the import path as
   written. To supply the module it calls vm_provide_module, which copies the
   source and the canonical name, and returns true. Returning false leaves the
   import to the usual file search. The canonical name names the module in
   errors and is its key in the module cache, so the same name means the same
   module; a scheme of its own, such as "plugin:tools/brush", keeps it apart
   from file paths. A resolver must not compile or run code in this VM. NULL
   removes it. */
MG_API void vm_set_module_resolver(VM *vm, MgModuleResolver resolver, void *userdata);
MG_API bool vm_provide_module(VM *vm, const char *canonical_name, const char *source,
                              size_t length);
/* Drops a module from the cache, so the next import of it runs the module
   again (as compiled into the importing code; compile again to pick up new
   source). NULL drops every module. Returns false if the module was not
   cached. */
MG_API bool vm_forget_module(VM *vm, const char *canonical_name);
/* Finds the file a relative path names, trying `importer`'s directory, the
   module paths and then the working directory. With `try_mg_extension`,
   "name" also matches "name.mg" in each directory. Writes the path that
   exists to `out` and returns true, or returns false if none does. */
bool vm_resolve_module_path(VM *vm, const char *importer, const char *path,
                            bool try_mg_extension, char *out, size_t out_size);

MG_API bool vm_save_bytecode(VM *vm, ObjFunction *function, const char *path);
/* Load a .mgc image from a file or from memory. Both check the format and
   run the verifier before anything can execute. On failure they return NULL
   and vm_last_error says why, with the kind "BytecodeError" (or "MemoryError"
   when the VM's memory limit stopped the load). */
MG_API ObjFunction *vm_load_bytecode(VM *vm, const char *path);
MG_API ObjFunction *vm_load_bytecode_from_memory(VM *vm, const void *data, size_t size);
/* Records an error for the host without printing it, as a failed load does. */
void vm_record_error(VM *vm, const char *kind, const char *format, ...);
MG_API void vm_push(VM *vm, Value value);
MG_API Value vm_pop(VM *vm);
MG_API VMRoot *vm_root_value(VM *vm, Value value);
MG_API bool vm_root_set(VM *vm, VMRoot *root, Value value);
MG_API Value vm_root_get(const VMRoot *root);
MG_API void vm_unroot_value(VM *vm, VMRoot *root);

/* Runtime error reporting */
MG_API void vm_runtime_error(VM *vm, const char *format, ...);
/* vm_runtime_error with a hint on how to fix the error, shown under it. */
void vm_runtime_error_hint(VM *vm, const char *hint, const char *format, ...);
MG_API const char *vm_last_error(VM *vm);
/* "RuntimeError", "DeadlineError" (see vm_set_deadline) or "CancelledError"
   for the last runtime error, "CompileError" after a failed compile; ""
   when there is none. */
MG_API const char *vm_last_error_kind(VM *vm);
/* The calls that led to the error, innermost first, one per line, as in
   "  at area (shapes.mg:12:9)". */
MG_API const char *vm_last_error_trace(VM *vm);
/* Where the error happened: line, 1-based byte column (0 when unknown) and
   file, and the function that was running. */
MG_API int vm_last_error_line(VM *vm);
MG_API int vm_last_error_column(VM *vm);
MG_API const char *vm_last_error_file(VM *vm);
MG_API const char *vm_last_error_function(VM *vm);
/* How to fix the last error, or "" when there is no hint. */
MG_API const char *vm_last_error_hint(VM *vm);
MG_API void vm_clear_error(VM *vm);

/* Execution deadlines. Once `ms_from_now` milliseconds have passed, the
   running script stops with a DeadlineError runtime error. Calls, loop back
   edges and vm.join (which cancels the child it waits for) check the
   deadline, so a native call that blocks, such as input(), is not
   interrupted. The deadline stays in force across runs until
   vm_clear_deadline. */
MG_API void vm_set_deadline(VM *vm, uint32_t ms_from_now);
MG_API void vm_clear_deadline(VM *vm);

/* Cancellation from the host, for example a Stop button. vm_request_cancel
   may be called from any thread while the VM exists: the running script
   stops with a CancelledError at its next check (the same points as the
   deadline), and its vm.spawn children are cancelled too. The request stays
   set until vm_clear_cancel, so later runs also stop at their first check.
   vm_clear_cancel and vm_cancel_requested are for the thread that runs the
   VM. */
MG_API void vm_request_cancel(VM *vm);
MG_API void vm_clear_cancel(VM *vm);
MG_API bool vm_cancel_requested(VM *vm);

/* Sandbox for scripts the host does not trust. A sandboxed VM refuses C
   header imports and __ffi_bind, file access (the fs module and io's file
   functions), environment variables, the working directory and vm.spawn:
   those built-ins return a PermissionError. Imports are found only in the
   host's module paths, and may not be absolute or contain "..". Off by
   default. */
MG_API void vm_set_sandbox(VM *vm, bool enabled);
MG_API bool vm_is_sandboxed(VM *vm);

/* Memory limit. When the memory the VM tracks for script values (objects,
   strings, arrays, dicts and stacks) would pass `max_bytes`, it collects
   garbage, and if that is not enough the script stops with a MemoryError
   runtime error. The check runs as memory grows, so one allocation can
   pass the limit before the script stops. Growth a script asks for by size
   (string.repeat, string.replace, array.extend, assigning past the end of
   an array, joining strings) is checked first, and an array that grows in
   a loop is caught within 1,024 calls or loop iterations. Allocator
   overhead and the VM's own tables are not counted, so the process uses
   somewhat more. Child VMs started by vm.spawn each get the same limit.
   0 removes it, like vm_clear_memory_limit. */
MG_API void vm_set_memory_limit(VM *vm, size_t max_bytes);
MG_API void vm_clear_memory_limit(VM *vm);

/* VM introspection (safe accessors that do not depend on struct layout) */
MG_API void mg_runtime_error_simple(VM *vm, const char *message);
/* A recoverable failure for a native function to return, as the built-ins
   do: an error value with this kind, message and hint (NULL for none),
   located at the calling script's current line. Returned from a native, it
   gives the script `null, err`, which `?` passes on and `try` catches;
   mg_runtime_error_simple stops the script instead. */
MG_API Value mg_error_value(VM *vm, const char *kind, const char *message, const char *hint);
MG_API void *mg_get_native_userdata(VM *vm);
MG_API int vm_frame_count(VM *vm);
MG_API int vm_stack_top(VM *vm);
MG_API size_t vm_bytes_allocated(VM *vm);
/* The most memory the VM has had allocated at once (as vm_bytes_allocated
   counts it) since it was created or the peak was last reset. Resetting sets
   the peak to the current amount, for example to measure one call. */
MG_API size_t vm_peak_bytes_allocated(VM *vm);
MG_API void vm_reset_peak_bytes_allocated(VM *vm);
MG_API bool vm_last_error_value(VM *vm, Value *out);

/* String introspection. vm_string_chars() returns NULL for non-strings and
   unflattened ropes; vm_string_length() always returns the logical byte
   length of a string. Use the VM-aware helpers to flatten or copy safely. */
MG_API const char *vm_string_chars(Value value);
MG_API int vm_string_length(Value value);
MG_API const char *vm_string_chars_resolved(VM *vm, Value value);
MG_API bool vm_string_copy(VM *vm, Value value, char *buffer, size_t capacity,
                           size_t *required);

/* ========================================================================
 * Object Allocation (requires VM for GC tracking)
 * ======================================================================== */
MG_API Obj *allocate_object(VM *vm, size_t size, ObjType type);
MG_API ObjString *copy_string(VM *vm, const char *chars, int length);
MG_API ObjString *take_string(VM *vm, char *chars, int length);
MG_API ObjString *concat_strings(VM *vm, ObjString *a, ObjString *b);
MG_API const char *string_chars(VM *vm, ObjString *string);
MG_API char string_char_at(ObjString *string, int index);
/* Notes which entry a text key was found in, in place of the older of two. */
static inline void dict_remember(ObjDict *dict, int entry_index) {
    if (entry_index > UINT16_MAX || dict->recent[0] == entry_index) return;
    dict->recent[1] = dict->recent[0];
    dict->recent[0] = (uint16_t)entry_index;
}
/* A string's hash. Joining strings leaves it to the first use, so that
   building a string piece by piece does not read all of it each time. */
MG_API uint32_t string_compute_hash(ObjString *string);
/* A string for text that is most likely the only one of its kind, such as a
   number's or a file's. copy_string() and take_string() look the text up in
   the string table and share one ObjString for equal texts, which names need;
   these leave the table out. new_text() copies `chars`, and take_text() takes
   over memory from malloc. */
ObjString *new_text(VM *vm, const char *chars, int length);
ObjString *take_text(VM *vm, char *chars, int length);
/* Where a string's own text goes when it is in the same block of memory. */
static inline char *string_inline_text(const ObjString *string) {
    return (char *)(uintptr_t)string + offsetof(ObjString, right);
}
static inline bool string_is_inline(const ObjString *string) {
    return string->chars == string_inline_text(string);
}
static inline uint32_t string_hash(ObjString *string) {
    return string->hash != 0 ? string->hash : string_compute_hash(string);
}
/* Where one byte of a string is, for an index inside it. The last bytes of a
   string built with += are a few pieces away, so a loop that adds to a string
   and reads its end does not copy all of it on every pass. For a byte further
   in, the pieces are joined, which makes later reads direct. */
const char *string_byte_at(VM *vm, ObjString *string, int index);
/* Whether two strings have the same text. */
bool strings_equal(ObjString *a, ObjString *b);
MG_API ObjFunction *new_function(VM *vm);
MG_API ObjClosure *new_closure(VM *vm, ObjFunction *function);
MG_API ObjUpvalue *new_upvalue(VM *vm, Value *slot);
MG_API ObjNative *new_native(VM *vm, NativeFn function, ObjString *name,
                             int arity);
MG_API ObjFFI *new_ffi(VM *vm, void *c_func, ObjString *name, int arity);
MG_API ObjNativeHandle *new_native_handle(VM *vm, ObjString *type_name,
                                          void *data,
                                          NativeHandleFinalizer finalizer);
MG_API ObjArray *new_array(VM *vm);
/* An array that takes `room` items before it has to grow. */
ObjArray *new_array_with_room(VM *vm, int room);
MG_API ObjDict *new_dict(VM *vm);
MG_API ObjStruct *new_struct(VM *vm, ObjString *name);
MG_API ObjInstance *new_instance(VM *vm, ObjStruct *klass);
MG_API ObjError *new_error(VM *vm, ObjString *kind, ObjString *message,
                           ObjString *file, int line, ObjString *function,
                           ObjString *hint);
MG_API ObjVMTask *new_vm_task(VM *vm, const char *path);
MG_API ObjCoroutine *new_coroutine(VM *vm, ObjClosure *closure);
MG_API void vm_task_destroy(ObjVMTask *task);

MG_API void array_push(VM *vm, ObjArray *array, Value value);
MG_API Value array_get(ObjArray *array, int index);
MG_API void array_set(VM *vm, ObjArray *array, int index, Value value);

MG_API bool dict_get(ObjDict *dict, ObjString *key, Value *value);
/* dict_set and dict_delete leave a read-only dict (an enum's) unchanged and
   return false. */
MG_API bool dict_set(VM *vm, ObjDict *dict, ObjString *key, Value value);
DictEntry *dict_find_entry(ObjDict *dict, ObjString *key);
/* A dict that takes `room` entries before it has to grow. */
ObjDict *new_dict_with_room(VM *vm, int room);
void dict_clear(ObjDict *dict);
/* Keys of any value. A key may be anything but null and NaN; two keys are
   the same key exactly when == says they are equal (see ObjDict).
   dict_set_value stores nothing and returns false for a key that is not
   valid, so check dict_key_is_valid first to tell that apart from an update
   of an existing key. */
MG_API bool dict_key_is_valid(Value key);
MG_API bool dict_get_value(ObjDict *dict, Value key, Value *value);
MG_API bool dict_set_value(VM *vm, ObjDict *dict, Value key, Value value);
MG_API bool dict_delete_value(ObjDict *dict, Value key);
MG_API void dict_adjust_capacity(VM *vm, ObjDict *dict, int capacity);
MG_API bool dict_delete(ObjDict *dict, ObjString *key);

/* ========================================================================
 * Garbage Collector
 * ======================================================================== */
MG_API void gc_collect(VM *vm);
MG_API void gc_minor_collect(VM *vm);
MG_API void gc_major_collect(VM *vm);
MG_API void remembered_set_add(VM *vm, Obj *old_obj);
void remembered_slot_add(VM *vm, Obj *old_obj, int slot);
/* The bytes of slot `size_class` - 1, and of any object's own memory. */
size_t slab_slot_size(int class_index);
/* vm->nursery_limit for the heap as it is now. */
size_t gc_nursery_limit(const VM *vm);
size_t object_size(const Obj *object);
/* Reports a MemoryError when the VM's memory plus `incoming` more bytes
   passes its limit, and returns true while that error stands. It never
   collects: callers run a full collection first where one is safe, unless
   `incoming` alone passes the limit. */
bool gc_memory_limit_reached(VM *vm, size_t incoming);

/* Counts `bytes` of memory the VM owns outside allocate_object, such as a
   grown array or stack. No collection can run here, so crossing the memory
   limit is only noted for the next safe point. It counts as young memory, since
   most of it belongs to new objects: a program that makes many small arrays
   then gets quick collections instead of full ones. */
static inline void vm_track_allocation(VM *vm, size_t bytes) {
    vm->bytes_allocated += bytes;
    if ((ptrdiff_t)bytes > 0) vm->young_bytes += bytes;
    if (vm->memory_limit != 0 && vm->bytes_allocated > vm->memory_limit) {
        vm->memory_limit_crossed = true;
    }
}

/* Arrays and dicts with fewer slots than this are remembered as a whole. */
#define REMEMBER_SLOTS_FROM 64

/* The write barrier of an array's item or a dict's entry. A collection then
   looks at that slot, and not at all the others of a large array or dict. Code
   that moves slots calls gc_slots_moved() first. */
static inline void gc_write_barrier_slot(VM *vm, Obj *old_obj, int slots, int slot,
                                         Value young_val) {
    if (!IS_OBJ(young_val) || !old_obj->is_old || AS_OBJ(young_val)->is_old) return;
    if (slots < REMEMBER_SLOTS_FROM) remembered_set_add(vm, old_obj);
    else remembered_slot_add(vm, old_obj, slot);
}

static inline void gc_slots_moved(VM *vm, Obj *object) {
    if (vm->remembered_slot_count > 0) remembered_set_add(vm, object);
}

static inline void gc_write_barrier(VM *vm, Obj *old_obj, Value young_val) {
    if (!IS_OBJ(young_val)) return;
    if (!old_obj->is_old) return;
    Obj *val_obj = AS_OBJ(young_val);
    if (!val_obj->is_old) {
        remembered_set_add(vm, old_obj);
    }
}
MG_API void gc_mark_value(VM *vm, Value value);
MG_API void gc_mark_object(VM *vm, Obj *object);

/* ========================================================================
 * Lexer
 * ======================================================================== */
MG_API void scanner_init(Scanner *scanner, const char *source);
MG_API Token scan_token(Scanner *scanner);

/* ========================================================================
 * Parser (produces AST)
 * ======================================================================== */
MG_API ASTNode *parse(const char *source, bool *had_error);

/* ========================================================================
 * Optimizer (constant folding on the AST)
 * ======================================================================== */
MG_API void optimize_ast(ASTNode *node);

/* ========================================================================
 * Compiler (AST -> Bytecode)
 * ======================================================================== */
MG_API ObjFunction *compile(VM *vm, ASTNode *ast);
/* Compiles a file to find its mistakes. Unlike vm_compile_named it takes a file
   with exports, which cannot run by itself, for the module it is. */
ObjFunction *mg_check_file(VM *vm, const char *source, const char *name);
/* compile_named for a file that others import: its function returns a dict of
   the exports. */
ObjFunction *mg_compile_module(VM *vm, ASTNode *ast, const char *name, int name_len);
/* An interactive session: scripts that run one after another and share their
   top-level variables (see compiler.c). */
typedef struct MgSession MgSession;
MgSession *mg_session_new(VM *vm);
void mg_session_free(MgSession *session);
/* Compiles and runs one entry. The results are the values of its last
   statement when that is an expression, without the nulls at the end. An
   error leaves the session usable; the entry's own variables exist once all
   of its declarations have run. */
InterpretResult mg_session_run(MgSession *session, const char *source, Value *results,
                               int max_results, int *result_count);
/* The parts of mg_session_run. The session keeps its own copy of the source,
   and `ast` when the entry compiles. */
int mg_session_keep_source(MgSession *session, const char *source);
/* The source of an entry by its number, which starts at 1, or NULL. */
const char *mg_session_source(MgSession *session, int number);
ObjFunction *mg_session_compile(MgSession *session, ASTNode *ast, const char *name);
ObjClosure *mg_session_closure(MgSession *session, ObjFunction *function);
void mg_session_keep_names(MgSession *session);
VM *mg_session_vm(MgSession *session);
MG_API ObjFunction *compile_named(VM *vm, ASTNode *ast, const char *name,
                                  int name_len);

/* ========================================================================
 * Static Checker
 * ======================================================================== */
MG_API bool mg_ast_has_nocheck(ASTNode *ast);
MG_API bool mg_ast_has_strict(ASTNode *ast);
MG_API bool mg_typecheck_ast(ASTNode *ast, bool force_check);
/* The same for the file `name`, which `vm` compiles: the exports of the
   modules it imports are checked as well. */
bool mg_typecheck_file(VM *vm, ASTNode *ast, const char *name);
/* The source of the module that `path`, a string token, names in the file
   `importer`, or NULL. The caller frees it. `name` gets the module's own name.
   It reports nothing: the import statement reports a module that is not
   there. */
char *mg_read_module(VM *vm, const char *importer, const Token *path, char *name,
                     size_t name_size);
/* Frees what mg_read_module() kept for import statements that were not
   compiled. */
void mg_forget_read_modules(void);

/* ========================================================================
 * Debug disassembly
 * ======================================================================== */
MG_API void disassemble_chunk(Chunk *chunk, const char *name);
/* Prints the instruction at `offset` and its data words; returns the offset
   of the next instruction. */
MG_API int disassemble_instruction(Chunk *chunk, int offset);
/* Number of code words the instruction at `offset` occupies, counting the
   inline JMP, AUX word, closure captures or struct field words after it;
   0 if the instruction or those words are malformed. */
int instruction_width(const Chunk *chunk, int offset);

#endif /* MAGNESIUM_H */
